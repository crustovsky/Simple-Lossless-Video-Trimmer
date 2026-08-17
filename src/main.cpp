// Entry point: window, GL context, mpv render loop, layout, shortcuts.
//
// Usage: trimmer VIDEO [--smoke]
//   --smoke: run ~180 frames unpaused, print what mpv reported, exit 0.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <future>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <epoxy/gl.h>
#include <GLFW/glfw3.h>

#include <imgui.h>
#include <imgui_impl_glfw.h>
#include <imgui_impl_opengl3.h>

#include <mpv/client.h>
#include <mpv/render_gl.h>

#include <nfd.h>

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

constexpr const char *VFR_WARNING =
    "Variable frame rate source: cuts may land off the previewed frame "
    "(CFR remux recommended).";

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

    // Probe + keyframe scan + GOP scan up front (still synchronous; the
    // async modal comes with the load step). The GOP scan must run at
    // load: an open-GOP source silently copy-splices into a broken export
    // otherwise.
    cutter::VideoInfo vinfo;
    std::vector<double> kfs;
    try {
        vinfo = cutter::probe(path);
        kfs = cutter::keyframes(path);
        vinfo.open_gop = cutter::is_open_gop(path, vinfo.vcodec);
    } catch (const std::exception &e) {
        die(e.what());
    }
    // probe() only throws for a missing video stream; a source it cannot
    // time (fps 0/0, zero duration) would otherwise limp along as a dead
    // Model. Fail loudly instead.
    if (vinfo.fps <= 0 || vinfo.total_frames <= 0)
        die("could not determine frame rate / duration of this source");
    if (vinfo.vfr)
        std::fprintf(stderr, "trimmer: warning: %s\n", VFR_WARNING);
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
    GLFWwindow *win = glfwCreateWindow(1280, 800, "trimmer", nullptr,
                                       nullptr);
    if (!win)
        die("glfwCreateWindow failed");
    // Keeps the toolbar row reachable; below this the layout has no
    // wrapping and controls would clip off the window edge.
    glfwSetWindowSizeLimits(win, 640, 480, GLFW_DONT_CARE, GLFW_DONT_CARE);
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

    // On failure (no session dbus / portal) the dialogs and NFD_Quit must
    // be skipped entirely: the portal backend dereferences its connection.
    const bool nfd_ok = NFD_Init() == NFD_OKAY;
    if (!nfd_ok)
        std::fprintf(stderr,
                     "trimmer: NFD_Init: %s (export dialogs unavailable)\n",
                     NFD_GetError());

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
    double time_pos = 0.0;
    // fps and total_frames were validated after probe(), so this is > 0.
    const double duration = vinfo.total_frames / vinfo.fps;

    bool skip_gaps = false;    // G: preview playback hops over gaps
    int shuttle_dir = 0;       // 0 = not shuttling; -1/+1 while J/L active
    double shuttle_speed = 1.0;
    std::string status;        // last action feedback (rejects, saves)
    const std::string base_name =
        std::filesystem::path(path).filename().string();
    int title_dirty = -1;  // model.dirty the window title last reflected

    auto seek_time = [&](double t) {
        char ts[32];
        std::snprintf(ts, sizeof ts, "%.6f", t);
        const char *cmd[] = {"seek", ts, "absolute+exact", nullptr};
        mpv_command_async(mpv, 0, cmd);
    };
    auto seek_frame = [&](int f) { seek_time(f / vinfo.fps); };
    // Any plain transport action means normal forward playback again; Space
    // after a J-shuttle must not resume in reverse at 8x.
    auto reset_shuttle = [&] {
        shuttle_dir = 0;
        shuttle_speed = 1.0;
        mpv_set_property(mpv, "speed", MPV_FORMAT_DOUBLE, &shuttle_speed);
        mpv_set_property_string(mpv, "play-dir", "+");
    };
    auto set_paused = [&](bool p) {
        reset_shuttle();
        int flag = p;
        mpv_set_property(mpv, "pause", MPV_FORMAT_FLAG, &flag);
    };
    // J/L shuttle: play at 1x in `dir`; repeat presses double, up to 8x.
    auto shuttle = [&](int dir, bool paused) {
        if (!paused && dir == shuttle_dir)
            shuttle_speed = std::min(shuttle_speed * 2.0, 8.0);
        else {
            shuttle_dir = dir;
            shuttle_speed = 1.0;
        }
        mpv_set_property(mpv, "speed", MPV_FORMAT_DOUBLE, &shuttle_speed);
        mpv_set_property_string(mpv, "play-dir", dir < 0 ? "-" : "+");
        int flag = 0;
        mpv_set_property(mpv, "pause", MPV_FORMAT_FLAG, &flag);
    };

    // Segment actions, shared by the keyboard and the toolbar buttons.
    auto do_split = [&](int f) {
        // The razor cuts wherever the playhead is, whatever segment it's
        // over (not just the selected one), so it works while playing.
        if (std::optional<int> idx = model.segment_at(f)) {
            if (!model.split(*idx, f))
                status = "Already a boundary here, nothing to cut.";
        } else {
            status = "Playhead is in a discarded gap, nothing to cut.";
        }
    };
    auto do_set_in = [&](int f) {
        if (!model.set_in(model.selected, f))
            status = "In point must be inside the selected segment.";
    };
    auto do_set_out = [&](int f) {
        if (!model.set_out(model.selected, f))
            status = "Out point must be inside the selected segment.";
    };
    auto do_cancel = [&] {
        if (!model.merge(model.selected))
            status = "Only one segment, nothing to cancel.";
    };
    auto do_delete = [&] {
        if (!model.delete_segment(model.selected))
            status = "Can't delete the last remaining segment.";
    };
    auto do_save = [&] {
        try {
            std::string p = model.save();
            status =
                "Saved " + std::filesystem::path(p).filename().string();
        } catch (const std::exception &e) {
            status = e.what();
        }
    };
    auto announce_skip = [&] {
        status = skip_gaps ? "Skip gaps: on" : "Skip gaps: off";
    };

    // --- export: dialog on the UI thread, render on a worker ------------
    // Progress lands in atomics (label under a mutex); the modal below
    // polls them and the future. One export at a time.
    std::atomic<bool> export_cancel{false};
    std::atomic<int> export_done{0}, export_total{0};
    std::mutex export_label_mu;
    std::string export_label;
    std::future<std::string> export_future;
    std::string pending_sep_dir;  // separate export awaiting the
    std::vector<std::string> pending_overwrites;  // overwrite confirmation
    int pending_dialog = 0;  // 1 = merged, 2 = separate; run between frames

    auto start_export = [&](bool merged, std::string target) {
        export_cancel = false;
        export_done = 0;
        export_total = 0;
        {
            std::lock_guard<std::mutex> lk(export_label_mu);
            export_label = "Preparing...";
        }
        cutter::Progress progress = [&](int done, int total,
                                        const std::string &label) {
            export_done = done;
            export_total = total;
            std::lock_guard<std::mutex> lk(export_label_mu);
            export_label = label;
        };
        // Everything crossing the thread boundary is copied except the
        // cancel flag and (inside `progress`) the progress atomics/label,
        // which the explicit wait before teardown keeps alive.
        export_future = std::async(
            std::launch::async,
            [merged, target = std::move(target), progress,
             source = model.source, segs = model.segments, vinfo, kfs,
             &export_cancel]() -> std::string {
                try {
                    if (merged) {
                        std::string out = cutter::export_merged(
                            source, segs, vinfo, kfs, target, progress,
                            &export_cancel);
                        return "Exported " +
                               std::filesystem::path(out).filename().string();
                    }
                    std::vector<std::string> outs = cutter::export_separate(
                        source, segs, vinfo, kfs, target, progress,
                        &export_cancel);
                    return "Exported " + std::to_string(outs.size()) +
                           " segment file(s).";
                } catch (const cutter::ExportCancelled &) {
                    return std::string("Export cancelled.");
                } catch (const std::exception &e) {
                    return "Export failed: " + std::string(e.what());
                }
            });
    };

    auto export_request = [&](bool merged) {
        if (export_future.valid())
            return;  // one export at a time
        if (!nfd_ok) {
            status = "File dialogs unavailable (NFD failed to initialize).";
            return;
        }
        std::filesystem::path src(model.source);
        std::string src_dir = src.parent_path().string();
        // A bare relative source has an empty parent; NFD only skips the
        // location hint on null, an empty string goes over dbus as-is.
        const char *def_dir = src_dir.empty() ? nullptr : src_dir.c_str();
        std::error_code ec;
        if (merged) {
            std::string suggested =
                src.stem().string() + "_trimmed" + src.extension().string();
            nfdchar_t *out = nullptr;
            nfdresult_t r =
                NFD_SaveDialog(&out, nullptr, 0, def_dir, suggested.c_str());
            if (r == NFD_OKAY) {
                std::string target(out);
                NFD_FreePath(out);
                // ffmpeg picks the muxer from the extension at the very
                // end of the render; a bare name would waste the whole run.
                if (!std::filesystem::path(target).has_extension())
                    target += src.extension().string();
                // The render runs ffmpeg with -y; the source must never be
                // a target or it is destroyed.
                if (std::filesystem::equivalent(target, model.source, ec)) {
                    status = "Refusing to overwrite the source file.";
                    return;
                }
                start_export(true, std::move(target));
            } else if (r == NFD_ERROR) {
                status = std::string("File dialog failed: ") + NFD_GetError();
            }
        } else {
            nfdchar_t *out = nullptr;
            nfdresult_t r = NFD_PickFolder(&out, def_dir);
            if (r == NFD_OKAY) {
                std::string dir(out);
                NFD_FreePath(out);
                // The save dialog confirms overwrites for the merged file;
                // do the same for the per-segment names, and refuse if one
                // of them is the source itself (a source named *_NNN).
                std::vector<std::string> existing;
                for (const std::string &p : cutter::separate_output_paths(
                         model.source,
                         static_cast<int>(model.segments.size()), dir)) {
                    if (std::filesystem::equivalent(p, model.source, ec)) {
                        status = "Refusing to overwrite the source file.";
                        return;
                    }
                    if (std::filesystem::exists(p, ec))
                        existing.push_back(
                            std::filesystem::path(p).filename().string());
                }
                if (existing.empty()) {
                    start_export(false, std::move(dir));
                } else {
                    pending_sep_dir = std::move(dir);
                    pending_overwrites = std::move(existing);
                }
            } else if (r == NFD_ERROR) {
                status = std::string("File dialog failed: ") + NFD_GetError();
            }
        }
    };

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

        if (title_dirty != static_cast<int>(model.dirty)) {
            title_dirty = model.dirty;
            std::string t = std::string(model.dirty ? "*" : "") + base_name +
                            " - trimmer";
            glfwSetWindowTitle(win, t.c_str());
        }

        mpv_get_property(mpv, "time-pos", MPV_FORMAT_DOUBLE, &time_pos);
        mpv_get_property(mpv, "dwidth", MPV_FORMAT_INT64, &dw);
        mpv_get_property(mpv, "dheight", MPV_FORMAT_INT64, &dh);
        int paused = 0, seeking = 0;
        mpv_get_property(mpv, "pause", MPV_FORMAT_FLAG, &paused);
        mpv_get_property(mpv, "seeking", MPV_FORMAT_FLAG, &seeking);
        // Keyed to the playhead as drawn (the seek target while one is in
        // flight), not raw time-pos, so edits land on the frame shown.
        const int cur_frame = std::clamp(
            static_cast<int>(
                std::lround(timeline.display_time(time_pos) * vinfo.fps)),
            0, vinfo.total_frames - 1);

        // Skip-gaps preview: while playing, hop over discarded ranges.
        // Reactive, checked against the live model every frame, so edits
        // made during playback take effect immediately. A frame or two of
        // gap can flash by before the seek lands; fine for a preview.
        // Reverse shuttle hops backwards; out of kept material pauses.
        if (skip_gaps && !paused && !seeking &&
            !model.segment_at(cur_frame)) {
            std::optional<int> target = shuttle_dir < 0
                                            ? model.prev_kept_frame(cur_frame)
                                            : model.next_kept_frame(cur_frame);
            if (target)
                seek_frame(*target);
            else
                set_paused(true);
        }

        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();
        ImGuiStyle &style = ImGui::GetStyle();
        style.FontScaleDpi = g_scale;

        // Modals block mouse input on the rest of the window by themselves,
        // but our key handling reads ImGui IO directly, so gate it too.
        const bool modal_up =
            export_future.valid() || !pending_sep_dir.empty();
        if (!io.WantTextInput && !modal_up) {
            const bool ctrl = io.KeyCtrl, shift = io.KeyShift;
            // Each key is checked independently, not an else-chain: two
            // keys landing in the same UI frame (easy during a seek stall)
            // must both fire, not drop the later one.
            if (ctrl && ImGui::IsKeyPressed(ImGuiKey_Z, false) && !shift) {
                if (!model.undo())
                    status = "Nothing to undo.";
            }
            if (ctrl && ((ImGui::IsKeyPressed(ImGuiKey_Z, false) && shift) ||
                         ImGui::IsKeyPressed(ImGuiKey_Y, false))) {
                if (!model.redo())
                    status = "Nothing to redo.";
            }
            if (ctrl && ImGui::IsKeyPressed(ImGuiKey_S, false))
                do_save();
            if (ctrl && ImGui::IsKeyPressed(ImGuiKey_E, false))
                pending_dialog = shift ? 2 : 1;  // Ctrl+E merged, +Shift sep.
            if (!ctrl) {
                if (ImGui::IsKeyPressed(ImGuiKey_Space, false)) {
                    reset_shuttle();
                    const char *cmd[] = {"cycle", "pause", nullptr};
                    mpv_command_async(mpv, 0, cmd);
                }
                if (ImGui::IsKeyPressed(ImGuiKey_J, false))
                    shuttle(-1, paused);
                if (ImGui::IsKeyPressed(ImGuiKey_K, false))
                    set_paused(true);
                if (ImGui::IsKeyPressed(ImGuiKey_L, false))
                    shuttle(1, paused);
                if (ImGui::IsKeyPressed(ImGuiKey_RightArrow)) {
                    if (shift) {
                        seek_time(time_pos + 1.0);
                    } else {
                        const char *cmd[] = {"frame-step", nullptr};
                        mpv_command_async(mpv, 0, cmd);
                    }
                }
                if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) {
                    if (shift) {
                        seek_time(time_pos - 1.0);
                    } else {
                        const char *cmd[] = {"frame-back-step", nullptr};
                        mpv_command_async(mpv, 0, cmd);
                    }
                }
                if (ImGui::IsKeyPressed(ImGuiKey_Home, false))
                    seek_frame(0);
                if (ImGui::IsKeyPressed(ImGuiKey_End, false))
                    seek_frame(vinfo.total_frames - 1);
                if (ImGui::IsKeyPressed(ImGuiKey_I, false))
                    do_set_in(cur_frame);
                if (ImGui::IsKeyPressed(ImGuiKey_O, false))
                    do_set_out(cur_frame);
                if (ImGui::IsKeyPressed(ImGuiKey_S, false))
                    do_split(cur_frame);
                if (ImGui::IsKeyPressed(ImGuiKey_Delete, false)) {
                    if (shift)
                        do_cancel();
                    else
                        do_delete();
                }
                if (ImGui::IsKeyPressed(ImGuiKey_G, false)) {
                    skip_gaps = !skip_gaps;
                    announce_skip();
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
        }

        ImGuiViewport *vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::Begin("##main", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoBringToFrontOnFocus);

        // The bottom block: toolbar, status line, timeline widget.
        float tl_h = Timeline::height() +
                     ImGui::GetTextLineHeightWithSpacing() +
                     ImGui::GetFrameHeightWithSpacing();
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
        if (ImGui::Button("Cut"))
            do_split(cur_frame);
        ImGui::SetItemTooltip("Razor split at the playhead (S)");
        ImGui::SameLine();
        if (ImGui::Button("Set In"))
            do_set_in(cur_frame);
        ImGui::SetItemTooltip("Set the selected segment's in point (I)");
        ImGui::SameLine();
        if (ImGui::Button("Set Out"))
            do_set_out(cur_frame);
        ImGui::SetItemTooltip("Set the selected segment's out point (O)");
        ImGui::SameLine();
        if (ImGui::Button("Cancel Segment"))
            do_cancel();
        ImGui::SetItemTooltip(
            "Dissolve the segment's boundaries into a neighbour, keeping "
            "its video (Shift+Del)");
        ImGui::SameLine();
        if (ImGui::Button("Delete Segment"))
            do_delete();
        ImGui::SetItemTooltip("Discard the selected segment (Del)");
        ImGui::SameLine();
        if (ImGui::Checkbox("Skip Gaps", &skip_gaps))
            announce_skip();
        ImGui::SetItemTooltip(
            "Preview the cut: playback hops over discarded gaps (G)");
        ImGui::SameLine();
        if (ImGui::Button("Save"))
            do_save();
        ImGui::SetItemTooltip("Save the project sidecar (Ctrl+S)");
        // Persistent VFR indicator: the status string is transient (any
        // action feedback overwrites it), and drifting cuts deserve a
        // notice that survives the session.
        if (vinfo.vfr) {
            ImGui::TextColored(ImVec4(0.95f, 0.75f, 0.2f, 1.0f), "[VFR]");
            ImGui::SetItemTooltip("%s", VFR_WARNING);
            ImGui::SameLine();
        }
        ImGui::TextUnformatted(status.c_str());
        timeline.draw(model, mpv, kfs, peaks ? &*peaks : nullptr, time_pos);

        // Export progress modal; polls the worker's future and progress.
        if (export_future.valid()) {
            if (!ImGui::IsPopupOpen("Exporting"))
                ImGui::OpenPopup("Exporting");
            if (ImGui::BeginPopupModal("Exporting", nullptr,
                                       ImGuiWindowFlags_AlwaysAutoResize)) {
                std::string label;
                {
                    std::lock_guard<std::mutex> lk(export_label_mu);
                    label = export_label;
                }
                int done = export_done, total = export_total;
                ImGui::TextUnformatted(label.c_str());
                char overlay[64];
                if (total > 0)
                    std::snprintf(overlay, sizeof overlay, "%d / %d frames",
                                  done, total);
                else
                    std::snprintf(overlay, sizeof overlay, "...");
                ImGui::ProgressBar(
                    total > 0 ? static_cast<float>(done) / total : 0.0f,
                    ImVec2(ImGui::GetFontSize() * 24.0f, 0.0f), overlay);
                ImGui::BeginDisabled(export_cancel);
                if (ImGui::Button("Cancel"))
                    export_cancel = true;  // terminates ffmpeg in flight
                ImGui::EndDisabled();
                if (export_future.wait_for(std::chrono::seconds(0)) ==
                    std::future_status::ready) {
                    status = export_future.get();
                    ImGui::CloseCurrentPopup();
                }
                ImGui::EndPopup();
            }
        }

        // Overwrite confirmation for the per-segment export names.
        if (!pending_sep_dir.empty()) {
            if (!ImGui::IsPopupOpen("Overwrite files?"))
                ImGui::OpenPopup("Overwrite files?");
            if (ImGui::BeginPopupModal("Overwrite files?", nullptr,
                                       ImGuiWindowFlags_AlwaysAutoResize)) {
                ImGui::TextUnformatted("This will overwrite:");
                for (const std::string &name : pending_overwrites)
                    ImGui::BulletText("%s", name.c_str());
                if (ImGui::Button("Overwrite")) {
                    start_export(false, std::move(pending_sep_dir));
                    pending_sep_dir.clear();
                    pending_overwrites.clear();
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (ImGui::Button("Cancel")) {
                    pending_sep_dir.clear();
                    pending_overwrites.clear();
                    ImGui::CloseCurrentPopup();
                }
                ImGui::EndPopup();
            }
        }
        ImGui::End();

        ImGui::Render();
        int fbw, fbh;
        glfwGetFramebufferSize(win, &fbw, &fbh);
        glViewport(0, 0, fbw, fbh);
        glClearColor(0.06f, 0.06f, 0.07f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        glfwSwapBuffers(win);

        // The native dialog blocks this loop; run it between frames (never
        // inside NewFrame/Render) and pause playback so mpv doesn't run on
        // behind it.
        if (pending_dialog) {
            set_paused(true);
            export_request(pending_dialog == 1);
            pending_dialog = 0;
        }

        if (smoke && ++frames >= 180)
            break;
    }
    // Stop still-running background work (their ffmpeg children would
    // otherwise keep the process alive long after the window is gone), and
    // join the export worker before teardown so the process doesn't linger
    // headless while ffmpeg observes the cancel.
    peaks_cancel = true;
    export_cancel = true;
    if (export_future.valid())
        export_future.wait();

    if (smoke) {
        double mpv_duration = 0.0;
        mpv_get_property(mpv, "duration", MPV_FORMAT_DOUBLE, &mpv_duration);
        std::printf(
            "smoke: frames=%d video=%" PRId64 "x%" PRId64
            " duration=%.3f time-pos=%.3f scale=%.2f segments=%zu kfs=%zu "
            "peaks=%zu\n",
            frames, dw, dh, mpv_duration, time_pos, g_scale.load(),
            model.segments.size(), kfs.size(),
            peaks ? peaks->mins.size() : 0);
    }

    mpv_render_context_free(rctx);
    mpv_terminate_destroy(mpv);
    vfbo.destroy();
    if (nfd_ok)
        NFD_Quit();
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    glfwDestroyWindow(win);
    glfwTerminate();
    if (peaks_future.valid())
        peaks_future.wait();
    return 0;
}
