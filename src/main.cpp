// Spike: mpv render API drawing into an ImGui layout, plus a scrubbable,
// zoomable timeline strip. Scope and exit criteria in CLAUDE.md ("Spike").
//
// Usage: trimmer VIDEO [--smoke]
//   --smoke: run ~180 frames unpaused, print what mpv reported, exit 0.

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>

#include <epoxy/gl.h>
#include <GLFW/glfw3.h>

#include <imgui.h>
#include <imgui_impl_glfw.h>
#include <imgui_impl_opengl3.h>

#include <mpv/client.h>
#include <mpv/render_gl.h>

namespace {

[[noreturn]] void die(const char *msg) {
    std::fprintf(stderr, "trimmer: %s\n", msg);
    std::exit(1);
}

void check_mpv(int status, const char *what) {
    if (status < 0) {
        std::fprintf(stderr, "trimmer: %s: %s\n", what, mpv_error_string(status));
        std::exit(1);
    }
}

void *gl_proc(void *, const char *name) {
    return reinterpret_cast<void *>(glfwGetProcAddress(name));
}

// Offscreen target mpv renders into; shown via ImGui::Image.
struct VideoFbo {
    GLuint fbo = 0, tex = 0;
    int w = 0, h = 0;

    // Returns true when the attachment was (re)created.
    bool ensure(int nw, int nh) {
        if (nw == w && nh == h && fbo)
            return false;
        destroy();
        w = nw;
        h = nh;
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, tex, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            die("video framebuffer incomplete");
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        return true;
    }

    void destroy() {
        if (fbo)
            glDeleteFramebuffers(1, &fbo);
        if (tex)
            glDeleteTextures(1, &tex);
        fbo = tex = 0;
        w = h = 0;
    }
};

struct TimelineView {
    double start = 0.0, end = 0.0;  // visible window, seconds
    double drag_t = -1.0;      // scrub target while the mouse is down
    double last_seek = -1.0;   // last keyframe-seek target sent to mpv
    bool dragging = false;     // moved past the click threshold
    double pending_t = -1.0;   // exact-seek target mpv hasn't landed on yet
};

void mpv_seek(mpv_handle *mpv, double t, const char *flags) {
    char ts[32];
    std::snprintf(ts, sizeof ts, "%.6f", t);
    const char *cmd[] = {"seek", ts, flags, nullptr};
    mpv_command_async(mpv, 0, cmd);
}

void fmt_time(double t, char *buf, size_t n) {
    if (t < 0)
        t = 0;
    int total = static_cast<int>(t);
    std::snprintf(buf, n, "%d:%02d:%06.3f", total / 3600, total / 60 % 60,
                  std::fmod(t, 60.0));
}

void mpv_run(mpv_handle *mpv, const char *name) {
    const char *cmd[] = {name, nullptr};
    mpv_command_async(mpv, 0, cmd);
}

// Full-width strip: zoomable view of [0, duration], click/drag seeks,
// adaptive ruler ticks, playhead.
void draw_timeline(mpv_handle *mpv, TimelineView &v, double duration,
                   double time_pos, float bar_h) {
    char cur[32], total[32];
    fmt_time(time_pos, cur, sizeof cur);
    fmt_time(duration, total, sizeof total);
    ImGui::Text("%s / %s  (%.1fx zoom, scroll to zoom, click to seek)", cur,
                total, duration > 0 ? duration / (v.end - v.start) : 1.0);
    if (duration <= 0)
        return;

    ImVec2 p = ImGui::GetCursorScreenPos();
    float w = ImGui::GetContentRegionAvail().x;
    ImGui::InvisibleButton("timeline", ImVec2(w, bar_h));
    bool hovered = ImGui::IsItemHovered();
    bool active = ImGui::IsItemActive();
    ImGuiIO &io = ImGui::GetIO();
    double span = v.end - v.start;
    auto to_x = [&](double t) {
        return p.x + static_cast<float>((t - v.start) / span * w);
    };
    auto to_t = [&](float x) { return v.start + (x - p.x) / w * span; };

    if (hovered && io.MouseWheel != 0.0f) {
        double t = to_t(io.MousePos.x);
        double min_span = std::min(0.1, duration);
        double ns = std::clamp(span * std::pow(1.3, -io.MouseWheel), min_span,
                               duration);
        v.start = std::clamp(t - (t - v.start) * (ns / span), 0.0,
                             duration - ns);
        v.end = v.start + ns;
        span = ns;
    }
    // Scrub like an NLE: fast keyframe seeks while dragging (exact seeks
    // decode from the previous keyframe and can't keep up), then one exact
    // seek on release to land on the precise frame. A plain click skips
    // the keyframe seek entirely; otherwise the video first snaps to the
    // nearest keyframe and then moves again to the exact target.
    if (ImGui::IsItemActivated()) {
        // Show the clicked frame on press, not on release.
        double t = std::clamp(to_t(io.MousePos.x), 0.0, duration);
        mpv_seek(mpv, t, "absolute+exact");
        v.pending_t = t;
    }
    if (active) {
        double t = std::clamp(to_t(io.MousePos.x), 0.0, duration);
        v.drag_t = t;
        if (!v.dragging && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 3.0f))
            v.dragging = true;
        if (v.dragging &&
            (v.last_seek < 0 ||
             std::abs(t - v.last_seek) / span * w >= 1.0)) {  // moved >= 1px
            mpv_seek(mpv, t, "absolute+keyframes");
            v.last_seek = t;
        }
    } else if (v.drag_t >= 0) {
        if (v.dragging) {
            mpv_seek(mpv, v.drag_t, "absolute+exact");
            v.pending_t = v.drag_t;
        }
        v.drag_t = -1.0;
        v.last_seek = -1.0;
        v.dragging = false;
    }

    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 p1(p.x + w, p.y + bar_h);
    dl->PushClipRect(p, p1, true);
    dl->AddRectFilled(p, p1, ImGui::GetColorU32(ImGuiCol_FrameBg), 4.0f);

    // Ruler: coarsest step from the list that still spaces ticks >= 80px.
    static const double steps[] = {0.1, 0.5, 1,   2,   5,    10,  30,
                                   60,  120, 300, 600, 1800, 3600};
    double step = steps[std::size(steps) - 1];
    for (double s : steps)
        if (s / span * w >= 80.0) {
            step = s;
            break;
        }
    ImU32 tick_col = ImGui::GetColorU32(ImGuiCol_Text, 0.35f);
    for (double t = std::ceil(v.start / step) * step; t <= v.end; t += step) {
        float x = to_x(t);
        dl->AddLine(ImVec2(x, p.y), ImVec2(x, p.y + bar_h * 0.35f), tick_col);
        char label[32];
        fmt_time(t, label, sizeof label);
        label[std::strlen(label) - 4] = '\0';  // drop .mmm for ruler labels
        dl->AddText(ImVec2(x + 3, p.y + 2), tick_col, label);
    }

    // While scrubbing, draw the playhead at the drag target so the UI
    // tracks the mouse even when the video lags a frame behind; after
    // release, hold it on the exact-seek target until mpv lands there, so
    // the playhead never flashes through intermediate positions.
    double head = time_pos;
    if (v.drag_t >= 0) {
        head = v.drag_t;
    } else if (v.pending_t >= 0) {
        head = v.pending_t;
        int seeking = 0;
        mpv_get_property(mpv, "seeking", MPV_FORMAT_FLAG, &seeking);
        if (!seeking && std::abs(time_pos - v.pending_t) < 0.5)
            v.pending_t = -1.0;
    }
    if (head >= v.start && head <= v.end) {
        float x = to_x(head);
        ImU32 col = IM_COL32(230, 60, 60, 255);
        dl->AddLine(ImVec2(x, p.y), ImVec2(x, p1.y), col, 2.0f);
        dl->AddTriangleFilled(ImVec2(x - 5, p.y), ImVec2(x + 5, p.y),
                              ImVec2(x, p.y + 6), col);
    }
    dl->PopClipRect();
}

std::atomic<bool> g_mpv_redraw{true};
std::atomic<float> g_scale{1.0f};

}  // namespace

int main(int argc, char **argv) {
    const char *path = nullptr;
    bool smoke = false;
    for (int i = 1; i < argc; i++) {
        if (std::strcmp(argv[i], "--smoke") == 0)
            smoke = true;
        else
            path = argv[i];
    }
    if (!path)
        die("usage: trimmer VIDEO [--smoke]");

    glfwSetErrorCallback([](int err, const char *desc) {
        std::fprintf(stderr, "glfw: error %d: %s\n", err, desc);
    });
    if (!glfwInit())
        die("glfwInit failed");
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GLFW_TRUE);
    GLFWwindow *win = glfwCreateWindow(1280, 800, "trimmer (spike)", nullptr,
                                       nullptr);
    if (!win)
        die("glfwCreateWindow failed");
    glfwMakeContextCurrent(win);
    glfwSwapInterval(1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    ImGui::StyleColorsDark();
    float sx = 1.0f, sy = 1.0f;
    glfwGetWindowContentScale(win, &sx, &sy);
    g_scale = sx;
    ImGui::GetStyle().ScaleAllSizes(sx);
    glfwSetWindowContentScaleCallback(
        win, [](GLFWwindow *, float nsx, float) { g_scale = nsx; });
    ImGui_ImplGlfw_InitForOpenGL(win, true);
    ImGui_ImplOpenGL3_Init("#version 330");

    mpv_handle *mpv = mpv_create();
    if (!mpv)
        die("mpv_create failed");
    // Without this mpv picks its own VO and opens its own window instead
    // of rendering through our render context.
    check_mpv(mpv_set_option_string(mpv, "vo", "libmpv"), "vo");
    check_mpv(mpv_set_option_string(mpv, "keep-open", "yes"), "keep-open");
    if (!smoke)
        check_mpv(mpv_set_option_string(mpv, "pause", "yes"), "pause");
    mpv_request_log_messages(mpv, "warn");
    check_mpv(mpv_initialize(mpv), "mpv_initialize");

    mpv_opengl_init_params gl_init{gl_proc, nullptr};
    mpv_render_param init_params[] = {
        {MPV_RENDER_PARAM_API_TYPE,
         const_cast<char *>(MPV_RENDER_API_TYPE_OPENGL)},
        {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &gl_init},
        {MPV_RENDER_PARAM_INVALID, nullptr},
    };
    mpv_render_context *rctx = nullptr;
    check_mpv(mpv_render_context_create(&rctx, mpv, init_params),
              "mpv_render_context_create");
    mpv_render_context_set_update_callback(
        rctx,
        [](void *) {
            g_mpv_redraw = true;
            glfwPostEmptyEvent();
        },
        nullptr);

    const char *loadcmd[] = {"loadfile", path, nullptr};
    check_mpv(mpv_command(mpv, loadcmd), "loadfile");

    VideoFbo vfbo;
    TimelineView view;
    bool view_init = false;
    int frames = 0;
    int64_t dw = 0, dh = 0;
    double duration = 0.0, time_pos = 0.0;

    while (!glfwWindowShouldClose(win)) {
        glfwPollEvents();
        for (;;) {
            mpv_event *ev = mpv_wait_event(mpv, 0);
            if (ev->event_id == MPV_EVENT_NONE)
                break;
            if (ev->event_id == MPV_EVENT_LOG_MESSAGE) {
                auto *m = static_cast<mpv_event_log_message *>(ev->data);
                std::fprintf(stderr, "mpv: [%s] %s", m->prefix, m->text);
            } else if (ev->event_id == MPV_EVENT_SHUTDOWN) {
                glfwSetWindowShouldClose(win, GLFW_TRUE);
            }
        }

        mpv_get_property(mpv, "duration", MPV_FORMAT_DOUBLE, &duration);
        mpv_get_property(mpv, "time-pos", MPV_FORMAT_DOUBLE, &time_pos);
        mpv_get_property(mpv, "dwidth", MPV_FORMAT_INT64, &dw);
        mpv_get_property(mpv, "dheight", MPV_FORMAT_INT64, &dh);
        if (!view_init && duration > 0) {
            view = {0.0, duration};
            view_init = true;
        }

        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();
        ImGuiStyle &style = ImGui::GetStyle();
        style.FontScaleDpi = g_scale;

        if (!io.WantTextInput) {
            if (ImGui::IsKeyPressed(ImGuiKey_Space, false)) {
                const char *cmd[] = {"cycle", "pause", nullptr};
                mpv_command_async(mpv, 0, cmd);
            }
            if (ImGui::IsKeyPressed(ImGuiKey_RightArrow))
                mpv_run(mpv, "frame-step");
            if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow))
                mpv_run(mpv, "frame-back-step");
        }

        ImGuiViewport *vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::Begin("##main", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoBringToFrontOnFocus);

        float bar_h = ImGui::GetFrameHeight() * 2.0f;
        float tl_h = ImGui::GetTextLineHeightWithSpacing() + bar_h +
                     style.ItemSpacing.y;
        ImVec2 avail = ImGui::GetContentRegionAvail();
        ImVec2 vid_area(avail.x, avail.y - tl_h - style.ItemSpacing.y);

        if (dw > 0 && dh > 0 && vid_area.x > 16 && vid_area.y > 16) {
            float aspect = static_cast<float>(dw) / static_cast<float>(dh);
            ImVec2 sz(vid_area.x, vid_area.x / aspect);
            if (sz.y > vid_area.y)
                sz = ImVec2(vid_area.y * aspect, vid_area.y);
            float fb_scale = io.DisplayFramebufferScale.x;
            bool resized = vfbo.ensure(static_cast<int>(sz.x * fb_scale),
                                       static_cast<int>(sz.y * fb_scale));
            if (g_mpv_redraw.exchange(false) || resized) {
                mpv_opengl_fbo fbo{static_cast<int>(vfbo.fbo), vfbo.w, vfbo.h,
                                   0};
                int flip_y = 1;
                mpv_render_param render_params[] = {
                    {MPV_RENDER_PARAM_OPENGL_FBO, &fbo},
                    {MPV_RENDER_PARAM_FLIP_Y, &flip_y},
                    {MPV_RENDER_PARAM_INVALID, nullptr},
                };
                mpv_render_context_render(rctx, render_params);
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
            }
            ImVec2 cur = ImGui::GetCursorPos();
            ImGui::SetCursorPos(ImVec2(cur.x + (vid_area.x - sz.x) / 2,
                                       cur.y + (vid_area.y - sz.y) / 2));
            ImGui::Image(static_cast<ImTextureID>(vfbo.tex), sz);
        }

        ImGui::SetCursorPosY(ImGui::GetWindowHeight() - tl_h -
                             style.WindowPadding.y);
        draw_timeline(mpv, view, duration, time_pos, bar_h);
        ImGui::End();

        ImGui::Render();
        int fbw, fbh;
        glfwGetFramebufferSize(win, &fbw, &fbh);
        glViewport(0, 0, fbw, fbh);
        glClearColor(0.06f, 0.06f, 0.07f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        glfwSwapBuffers(win);

        if (smoke && ++frames >= 180)
            break;
    }

    if (smoke)
        std::printf(
            "smoke: frames=%d video=%" PRId64 "x%" PRId64
            " duration=%.3f time-pos=%.3f scale=%.2f\n",
            frames, dw, dh, duration, time_pos, g_scale.load());

    mpv_render_context_free(rctx);
    mpv_terminate_destroy(mpv);
    vfbo.destroy();
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    glfwDestroyWindow(win);
    glfwTerminate();
    return 0;
}
