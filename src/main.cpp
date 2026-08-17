// Entry point: window, GL context, mpv render loop, layout, shortcuts.
//
// Usage: trimmer VIDEO [--smoke]
//   --smoke: run ~180 frames unpaused, print what mpv reported, exit 0.

#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <optional>
#include <string>

#include <epoxy/gl.h>
#include <GLFW/glfw3.h>

#include <imgui.h>
#include <imgui_impl_glfw.h>
#include <imgui_impl_opengl3.h>

#include <mpv/client.h>
#include <mpv/render_gl.h>

#include "cutter.h"
#include "model.h"
#include "timeline.h"
#include "waveform.h"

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

    // Probe + keyframe scan up front (still synchronous; the async modal
    // comes with the export/load step).
    cutter::VideoInfo vinfo;
    std::vector<double> kfs;
    try {
        vinfo = cutter::probe(path);
        kfs = cutter::keyframes(path);
    } catch (const std::exception &e) {
        die(e.what());
    }
    // probe() only throws for a missing video stream; a source it cannot
    // time (fps 0/0, zero duration) would otherwise limp along as a dead
    // Model. Fail loudly instead.
    if (vinfo.fps <= 0 || vinfo.total_frames <= 0)
        die("could not determine frame rate / duration of this source");
    if (vinfo.vfr)
        std::fprintf(stderr,
                     "trimmer: warning: variable frame rate source; frame "
                     "mapping may drift (CFR remux recommended)\n");
    Model model(path, vinfo.fps, vinfo.total_frames);
    try {
        model.load_sidecar();
    } catch (const std::exception &e) {
        std::fprintf(stderr, "trimmer: %s (ignoring sidecar)\n", e.what());
    }
    std::atomic<bool> peaks_cancel{false};
    auto peaks_future = std::async(
        std::launch::async,
        [src = std::string(path),
         &peaks_cancel]() -> std::optional<waveform::Peaks> {
            try {
                return waveform::get(src, &peaks_cancel);
            } catch (const std::exception &e) {
                std::fprintf(stderr, "trimmer: waveform: %s\n", e.what());
                return std::nullopt;
            }
        });
    std::optional<waveform::Peaks> peaks;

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
    Timeline timeline;
    int frames = 0;
    int64_t dw = 0, dh = 0;
    double mpv_duration = 0.0, time_pos = 0.0;
    const double duration =
        vinfo.fps > 0 ? vinfo.total_frames / vinfo.fps : 0.0;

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
        if (peaks_future.valid() &&
            peaks_future.wait_for(std::chrono::seconds(0)) ==
                std::future_status::ready)
            peaks = peaks_future.get();

        mpv_get_property(mpv, "duration", MPV_FORMAT_DOUBLE, &mpv_duration);
        mpv_get_property(mpv, "time-pos", MPV_FORMAT_DOUBLE, &time_pos);
        mpv_get_property(mpv, "dwidth", MPV_FORMAT_INT64, &dw);
        mpv_get_property(mpv, "dheight", MPV_FORMAT_INT64, &dh);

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
            if (ImGui::IsKeyPressed(ImGuiKey_RightArrow)) {
                const char *cmd[] = {"frame-step", nullptr};
                mpv_command_async(mpv, 0, cmd);
            }
            if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) {
                const char *cmd[] = {"frame-back-step", nullptr};
                mpv_command_async(mpv, 0, cmd);
            }
            if (ImGui::IsKeyPressed(ImGuiKey_Backslash, false))
                timeline.zoom_fit(duration);
            if (ImGui::IsKeyPressed(ImGuiKey_Equal) ||
                ImGui::IsKeyPressed(ImGuiKey_KeypadAdd))
                timeline.zoom_at(time_pos, 1.0 / 1.4, duration);
            if (ImGui::IsKeyPressed(ImGuiKey_Minus) ||
                ImGui::IsKeyPressed(ImGuiKey_KeypadSubtract))
                timeline.zoom_at(time_pos, 1.4, duration);
        }

        ImGuiViewport *vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::Begin("##main", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoBringToFrontOnFocus);

        float tl_h = Timeline::height();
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
        timeline.draw(model, mpv, kfs, peaks ? &*peaks : nullptr, time_pos);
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
    // Stop a still-running peak extraction (its ffmpeg child would
    // otherwise keep the process alive long after the window is gone).
    peaks_cancel = true;

    if (smoke)
        std::printf(
            "smoke: frames=%d video=%" PRId64 "x%" PRId64
            " duration=%.3f time-pos=%.3f scale=%.2f segments=%zu kfs=%zu "
            "peaks=%zu\n",
            frames, dw, dh, mpv_duration, time_pos, g_scale.load(),
            model.segments.size(), kfs.size(),
            peaks ? peaks->mins.size() : 0);

    mpv_render_context_free(rctx);
    mpv_terminate_destroy(mpv);
    vfbo.destroy();
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    glfwDestroyWindow(win);
    glfwTerminate();
    if (peaks_future.valid())
        peaks_future.wait();
    return 0;
}
