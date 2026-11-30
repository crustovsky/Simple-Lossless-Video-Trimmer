// Entry point: window, GL context, mpv render loop, layout, shortcuts.
//
// Usage: trimmer [VIDEO] [--smoke]
//   With no VIDEO an open dialog appears; Ctrl+O opens another file.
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

constexpr const char *NO_FILE_HINT = "No file loaded. Ctrl+O opens one.";

// The load-time scan, run on a worker thread: probe + keyframe scan + GOP
// scan (the keyframe scan reads every packet and takes seconds on long
// recordings). Errors and cancellation come back as data, not exceptions;
// the UI thread decides what to do with them.
struct LoadResult {
    cutter::VideoInfo vinfo;
    std::vector<double> kfs;
    std::string error;       // non-empty on failure
    bool cancelled = false;
};

LoadResult scan_source(const std::string &src,
                       const std::atomic<bool> *cancel) {
    LoadResult r;
    try {
        r.vinfo = cutter::probe(src, cancel);
        // probe() only throws for a missing video stream; a source it
        // cannot time (fps 0/0, zero duration) would limp as a dead Model.
        if (r.vinfo.fps <= 0 || r.vinfo.total_frames <= 0) {
            r.error = "could not determine frame rate / duration of " + src;
            return r;
        }
        r.kfs = cutter::keyframes(src, cancel);
        // Must happen at load: an open-GOP source silently copy-splices
        // into a broken export otherwise.
        r.vinfo.open_gop = cutter::is_open_gop(src, r.vinfo.vcodec, cancel);
    } catch (const cutter::LoadCancelled &) {
        r.cancelled = true;
    } catch (const std::exception &e) {
        r.error = e.what();
    }
    return r;
}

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
    if (smoke && !path)
        die("usage: trimmer VIDEO --smoke (smoke mode needs a file)");

    // All source state is empty until the first async load completes;
    // Ctrl+O starts another load and swaps it in on success.
    std::optional<Model> model;
    cutter::VideoInfo vinfo;
    std::vector<double> kfs;
    std::optional<waveform::Peaks> peaks;
    std::atomic<bool> peaks_cancel{false};
    std::future<std::optional<waveform::Peaks>> peaks_future;
    std::atomic<bool> load_cancel{false};
    std::future<LoadResult> load_future;
    std::string loading_path;
    std::string loading_name;  // its filename, for the modal and the title
    std::string last_open_dir;  // open dialog reopens where the last
                                // successful load came from
    std::string last_export_dir;  // export dialogs reopen at the last
                                  // export destination (source dir until
                                  // the first export)

    glfwSetErrorCallback([](int err, const char *desc) {
        std::fprintf(stderr, "glfw: error %d: %s\n", err, desc);
    });
    if (!glfwInit())
        die("glfwInit failed");
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GLFW_TRUE);
    // The desktop icon resolves by app id (installed trimmer.desktop +
    // hicolor icon); Wayland compositors ignore window-set icons entirely.
    // The hints exist since GLFW 3.4, so guard for older build machines.
#ifdef GLFW_WAYLAND_APP_ID
    glfwWindowHintString(GLFW_WAYLAND_APP_ID, "trimmer");
#endif
#ifdef GLFW_X11_CLASS_NAME
    glfwWindowHintString(GLFW_X11_CLASS_NAME, "trimmer");
    glfwWindowHintString(GLFW_X11_INSTANCE_NAME, "trimmer");
#endif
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
    glfwSetWindowContentScaleCallback(
        win, [](GLFWwindow *, float nsx, float) { g_scale = nsx; });
    // UI scaling happens per frame in the loop: on Wayland GLFW already
    // renders the framebuffer at monitor scale, so scaling fonts/style by
    // the content scale too would double-apply it (everything 2x on a
    // scale-2 monitor). Only the part the framebuffer does not cover may
    // be applied, and that ratio is only known once the surface is up.
    const ImGuiStyle base_style = ImGui::GetStyle();
    float applied_scale = 1.0f;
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

    VideoFbo vfbo;
    Timeline timeline;
    int frames = 0;
    int64_t dw = 0, dh = 0;
    double time_pos = 0.0;

    bool skip_gaps = false;    // G: preview playback hops over gaps
    int shuttle_dir = 0;       // 0 = not shuttling; -1/+1 while J/L active
    double shuttle_speed = 1.0;
    std::string status;        // last action feedback (rejects, saves)
    bool status_error = false;  // failures draw the status in red
    bool show_help = false;    // F1 / Help button: shortcut reference
    std::string base_name;     // loaded file's name; empty before a load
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
        mpv_set_property_string(mpv, "play-direction", "+");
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
        mpv_set_property_string(mpv, "play-direction", dir < 0 ? "-" : "+");
        int flag = 0;
        mpv_set_property(mpv, "pause", MPV_FORMAT_FLAG, &flag);
    };

    // Everything user-facing lands in the status strip through here;
    // failures are flagged so they render in red.
    auto set_status = [&](std::string msg, bool error = false) {
        status = std::move(msg);
        status_error = error;
    };

    // Segment actions, shared by the keyboard and the toolbar buttons.
    // All callers are gated on a loaded model.
    auto do_split = [&](int f) {
        // The razor cuts wherever the playhead is, whatever segment it's
        // over (not just the selected one), so it works while playing.
        if (std::optional<int> idx = model->segment_at(f)) {
            if (!model->split(*idx, f))
                set_status("Already a boundary here, nothing to cut.");
        } else {
            set_status("Playhead is in a discarded gap, nothing to cut.");
        }
    };
    auto do_set_in = [&](int f) {
        if (!model->set_in(model->selected, f))
            set_status("In point must be inside the selected segment.");
    };
    auto do_set_out = [&](int f) {
        if (!model->set_out(model->selected, f))
            set_status("Out point must be inside the selected segment.");
    };
    auto do_cancel = [&] {
        if (!model->merge(model->selected))
            set_status("Only one segment, nothing to cancel.");
    };
    auto do_delete = [&] {
        if (!model->delete_segment(model->selected))
            set_status("Can't delete the last remaining segment.");
    };
    auto do_save = [&] {
        try {
            std::string p = model->save();
            set_status("Saved " +
                       std::filesystem::path(p).filename().string());
        } catch (const std::exception &e) {
            set_status(e.what(), true);
        }
    };
    auto announce_skip = [&] {
        set_status(skip_gaps ? "Skip gaps: on" : "Skip gaps: off");
    };

    // --- export: dialog on the UI thread, render on a worker ------------
    // Progress lands in atomics (label under a mutex); the modal below
    // polls them and the future. One export at a time.
    std::atomic<bool> export_cancel{false};
    std::atomic<int> export_done{0}, export_total{0};
    std::mutex export_label_mu;
    std::string export_label;
    std::future<std::string> export_future;
    // An export awaiting the overwrite confirmation: the folder of a
    // separate export or the file of a merged one, plus the names at risk.
    std::string pending_export_target;
    bool pending_export_merged = false;
    std::vector<std::string> pending_overwrites;
    // The window's close button was pressed with unsaved edits.
    bool pending_close = false;
    // Native dialogs run on a worker thread: the portal call blocks until
    // the user picks, and a blocked main loop stops answering Wayland
    // pings (the compositor then flags the app as frozen). The loop keeps
    // rendering behind a wait modal and acts on the result when it lands.
    enum class Dialog { None, ExportMerged, ExportSeparate, Open };
    Dialog pending_dialog = Dialog::None;
    struct DialogOutcome {
        Dialog kind = Dialog::None;
        nfdresult_t res = NFD_CANCEL;
        std::string path;  // chosen path, or the error text on NFD_ERROR
    };
    std::future<DialogOutcome> dialog_future;
    std::string pending_open_path;  // chosen file awaiting dirty-discard OK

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
             source = model->source, segs = model->segments, vinfo, kfs,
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

    // Runs only the blocking NFD call on the worker; everything that reads
    // or writes app state stays on the main thread (computed before the
    // launch, or applied in finish_dialog when the result lands).
    auto launch_dialog = [&](Dialog kind) {
        if (kind == Dialog::None || dialog_future.valid())
            return;  // one dialog at a time
        if (!nfd_ok) {
            set_status("File dialogs unavailable (NFD failed to initialize).",
                   true);
            return;
        }
        if (kind == Dialog::Open) {
            if (load_future.valid() || export_future.valid())
                return;
        } else if (!model || export_future.valid()) {
            return;  // nothing to export / one export at a time
        }
        std::string src_dir, suggested;
        if (kind != Dialog::Open) {
            std::filesystem::path src(model->source);
            src_dir = last_export_dir.empty() ? src.parent_path().string()
                                              : last_export_dir;
            suggested =
                src.stem().string() + "_trimmed" + src.extension().string();
        } else {
            src_dir = last_open_dir;  // reopen where the last load was
        }
        dialog_future = std::async(
            std::launch::async, [kind, src_dir, suggested] {
                // A bare relative source has an empty parent; NFD only
                // skips the location hint on null, an empty string goes
                // over dbus as-is.
                const char *def_dir =
                    src_dir.empty() ? nullptr : src_dir.c_str();
                DialogOutcome o;
                o.kind = kind;
                nfdchar_t *out = nullptr;
                switch (kind) {
                case Dialog::Open: {
                    // The Python app's list plus m4v; the portal adds an
                    // all-files option by itself. Keeps project
                    // .json sidecars out of sight: they are restored by
                    // opening the video, never opened directly.
                    nfdfilteritem_t filter[] = {
                        {"Video files",
                         "mp4,mkv,mov,webm,avi,m4v"}};
                    o.res = NFD_OpenDialog(&out, filter, 1, def_dir);
                    break;
                }
                case Dialog::ExportMerged:
                    o.res = NFD_SaveDialog(&out, nullptr, 0, def_dir,
                                           suggested.c_str());
                    break;
                case Dialog::ExportSeparate:
                    o.res = NFD_PickFolder(&out, def_dir);
                    break;
                case Dialog::None:
                    break;
                }
                if (o.res == NFD_OKAY) {
                    o.path = out;
                    NFD_FreePath(out);
                } else if (o.res == NFD_ERROR) {
                    o.path = NFD_GetError();
                }
                return o;
            });
    };

    // --- load: scan on a worker, swap the state in on success -----------
    // Nothing about the currently loaded source is touched until the scan
    // succeeds; a failed or cancelled load leaves it fully intact.
    auto begin_load = [&](std::string p) {
        loading_path = std::move(p);
        loading_name =
            std::filesystem::path(loading_path).filename().string();
        load_cancel = false;
        load_future = std::async(std::launch::async,
                                 [src = loading_path, &load_cancel] {
                                     return scan_source(src, &load_cancel);
                                 });
    };

    auto finish_load = [&](LoadResult res) {
        if (res.cancelled) {
            set_status("Load cancelled.");
            return;
        }
        if (!res.error.empty()) {
            if (smoke)
                die(res.error.c_str());  // smoke must fail, not limp
            std::fprintf(stderr, "trimmer: %s\n", res.error.c_str());
            set_status("Load failed: " + res.error, true);
            return;
        }
        vinfo = res.vinfo;
        kfs = std::move(res.kfs);
        model.emplace(loading_path, vinfo.fps, vinfo.total_frames);
        // Say up front what an export will not carry; finding out after
        // an hour of cutting is too late.
        std::string note;
        if (!vinfo.dropped_streams.empty())
            note = "Export keeps video and audio only (leaves out " +
                   vinfo.dropped_streams + ").";
        try {
            if (model->load_sidecar())
                note = "Restored edits from sidecar." +
                       (note.empty() ? "" : " " + note);
            if (cutter::seeks_imprecisely(vinfo))
                set_status(cutter::IMPRECISE_SOURCE_ERROR, true);
            else if (!note.empty())
                set_status(note);
        } catch (const std::exception &e) {
            std::fprintf(stderr, "trimmer: %s (ignoring sidecar)\n",
                         e.what());
            set_status(e.what(), true);
        }
        if (vinfo.vfr)
            std::fprintf(stderr, "trimmer: warning: %s\n", VFR_WARNING);
        base_name = loading_name;
        last_open_dir = std::filesystem::path(loading_path)
                            .parent_path()
                            .string();
        title_dirty = -1;       // window title picks up the new name
        timeline = Timeline();  // fresh view for the new source
        const char *cmd[] = {"loadfile", model->source.c_str(), nullptr};
        check_mpv(mpv_command(mpv, cmd), "loadfile");
        // Only now retire the previous source's waveform and start the new
        // extraction (the wait is short: that extraction has usually long
        // finished, and the cancel SIGTERMs it otherwise).
        peaks_cancel = true;
        if (peaks_future.valid())
            peaks_future.wait();
        peaks_cancel = false;
        peaks.reset();
        peaks_future = std::async(
            std::launch::async,
            [src = model->source,
             &peaks_cancel]() -> std::optional<waveform::Peaks> {
                try {
                    return waveform::get(src, &peaks_cancel);
                } catch (const std::exception &e) {
                    std::fprintf(stderr, "trimmer: waveform: %s\n",
                                 e.what());
                    return std::nullopt;
                }
            });
    };

    auto finish_dialog = [&](DialogOutcome o) {
        // Closing the portal dialog with Esc or the titlebar X reports
        // portal response 2 ("ended some other way"), which NFD maps to
        // an error; it is a cancel in every practical sense.
        if (o.res == NFD_ERROR &&
            o.path.find("response code 2") != std::string::npos)
            o.res = NFD_CANCEL;
        if (o.res == NFD_ERROR) {
            set_status("File dialog failed: " + o.path, true);
            return;
        }
        if (o.res != NFD_OKAY) {  // cancelled
            if (o.kind == Dialog::Open && !model)
                set_status(NO_FILE_HINT);
            return;
        }
        std::error_code ec;
        switch (o.kind) {
        case Dialog::Open:
            if (model && model->dirty)
                pending_open_path = std::move(o.path);  // confirm discard
            else
                begin_load(std::move(o.path));
            break;
        case Dialog::ExportMerged: {
            std::string target = o.path;
            // ffmpeg picks the muxer from the extension at the very end
            // of the render; a bare name would waste the whole run.
            if (!std::filesystem::path(target).has_extension())
                target +=
                    std::filesystem::path(model->source).extension().string();
            // The render runs ffmpeg with -y; the source must never be a
            // target or it is destroyed.
            if (std::filesystem::equivalent(target, model->source, ec)) {
                set_status("Refusing to overwrite the source file.", true);
                return;
            }
            last_export_dir =
                std::filesystem::path(target).parent_path().string();
            // The save dialog confirmed the name as typed; with the
            // extension added it may be a different, existing file.
            if (target != o.path && std::filesystem::exists(target, ec)) {
                pending_overwrites = {
                    std::filesystem::path(target).filename().string()};
                pending_export_target = std::move(target);
                pending_export_merged = true;
            } else {
                start_export(true, std::move(target));
            }
            break;
        }
        case Dialog::ExportSeparate: {
            last_export_dir = o.path;
            // The save dialog confirms overwrites for the merged file; do
            // the same for the per-segment names, and refuse if one of
            // them is the source itself (a source named *_NNN).
            std::vector<std::string> existing;
            for (const std::string &p : cutter::separate_output_paths(
                     model->source, static_cast<int>(model->segments.size()),
                     o.path)) {
                if (std::filesystem::equivalent(p, model->source, ec)) {
                    set_status("Refusing to overwrite the source file.", true);
                    return;
                }
                if (std::filesystem::exists(p, ec))
                    existing.push_back(
                        std::filesystem::path(p).filename().string());
            }
            if (existing.empty()) {
                start_export(false, std::move(o.path));
            } else {
                pending_export_target = std::move(o.path);
                pending_export_merged = false;
                pending_overwrites = std::move(existing);
            }
            break;
        }
        case Dialog::None:
            break;
        }
    };

    if (path) {
        // Absolute, so ffmpeg can't read a relative name as an option
        // ("-clip.mp4") or a protocol ("ep1: title.mp4").
        std::error_code ec;
        std::filesystem::path abs = std::filesystem::absolute(path, ec);
        begin_load(ec ? std::string(path) : abs.string());
    } else if (nfd_ok)
        pending_dialog = Dialog::Open;  // dialog right after the first frame
    else
        die("usage: trimmer VIDEO [--smoke] (no file dialog available)");

    bool mpv_quit = false;  // mpv shut down by itself: no prompts
    while (!glfwWindowShouldClose(win)) {
        glfwPollEvents();
        // Closing with unsaved edits asks first (as the Python app does).
        // Work in flight is cancelled so the prompt isn't stuck behind
        // its modal.
        if (glfwWindowShouldClose(win) && !mpv_quit && !smoke && model &&
            model->dirty) {
            glfwSetWindowShouldClose(win, GLFW_FALSE);
            pending_close = true;
            export_cancel = true;
            load_cancel = true;
            pending_open_path.clear();
            pending_export_target.clear();
            pending_overwrites.clear();
        }
        for (;;) {
            mpv_event *ev = mpv_wait_event(mpv, 0);
            if (ev->event_id == MPV_EVENT_NONE)
                break;
            if (ev->event_id == MPV_EVENT_LOG_MESSAGE) {
                auto *m = static_cast<mpv_event_log_message *>(ev->data);
                std::fprintf(stderr, "mpv: [%s] %s", m->prefix, m->text);
            } else if (ev->event_id == MPV_EVENT_SHUTDOWN) {
                mpv_quit = true;
                glfwSetWindowShouldClose(win, GLFW_TRUE);
            }
        }
        if (peaks_future.valid() &&
            peaks_future.wait_for(std::chrono::seconds(0)) ==
                std::future_status::ready)
            peaks = peaks_future.get();

        const int dirty_now = model && model->dirty;
        if (title_dirty != dirty_now) {
            title_dirty = dirty_now;
            std::string t = dirty_now ? "*" : "";
            t += base_name.empty() ? "trimmer" : base_name + " - trimmer";
            glfwSetWindowTitle(win, t.c_str());
        }

        mpv_get_property(mpv, "time-pos", MPV_FORMAT_DOUBLE, &time_pos);
        mpv_get_property(mpv, "dwidth", MPV_FORMAT_INT64, &dw);
        mpv_get_property(mpv, "dheight", MPV_FORMAT_INT64, &dh);
        int paused = 0, seeking = 0;
        mpv_get_property(mpv, "pause", MPV_FORMAT_FLAG, &paused);
        mpv_get_property(mpv, "seeking", MPV_FORMAT_FLAG, &seeking);
        const double duration =
            model ? model->total_frames / model->fps : 0.0;
        // Keyed to the playhead as drawn (the seek target while one is in
        // flight), not raw time-pos, so edits land on the frame shown.
        const int cur_frame =
            model ? std::clamp(static_cast<int>(std::lround(
                                   timeline.display_time(time_pos) *
                                   vinfo.fps)),
                               0, vinfo.total_frames - 1)
                  : 0;

        // Skip-gaps preview: while playing, hop over discarded ranges.
        // Reactive, checked against the live model every frame, so edits
        // made during playback take effect immediately. A frame or two of
        // gap can flash by before the seek lands; fine for a preview.
        // Reverse shuttle hops backwards; out of kept material pauses.
        if (model && skip_gaps && !paused && !seeking &&
            !model->segment_at(cur_frame)) {
            std::optional<int> target =
                shuttle_dir < 0 ? model->prev_kept_frame(cur_frame)
                                : model->next_kept_frame(cur_frame);
            if (target)
                seek_frame(*target);
            else
                set_paused(true);
        }

        // Effective UI scale: content scale over framebuffer scale. On
        // Wayland the framebuffer is already monitor-scaled (ratio == 1,
        // nothing to do); on X11 the framebuffer is 1:1 and the content
        // scale is applied here. Quantized so integer rounding of the
        // pixel sizes can't jitter it during resizes.
        int lw = 0, lh = 0, pw = 0, ph = 0;
        glfwGetWindowSize(win, &lw, &lh);
        glfwGetFramebufferSize(win, &pw, &ph);
        const float fb_ratio = lw > 0 ? static_cast<float>(pw) / lw : 1.0f;
        const float ui_scale =
            std::round(g_scale / fb_ratio * 20.0f) / 20.0f;
        ImGuiStyle &style = ImGui::GetStyle();
        if (ui_scale != applied_scale) {
            // Rescale from the pristine style, not the current one:
            // repeated in-place ScaleAllSizes calls compound rounding.
            const float dpi = style.FontScaleDpi;
            style = base_style;
            style.ScaleAllSizes(ui_scale);
            style.FontScaleDpi = dpi;
            applied_scale = ui_scale;
        }
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();
        style.FontScaleDpi = ui_scale;

        // Modals block mouse input on the rest of the window by themselves,
        // but our key handling reads ImGui IO directly, so gate it too.
        const bool modal_up = export_future.valid() ||
                              !pending_export_target.empty() ||
                              load_future.valid() ||
                              !pending_open_path.empty() ||
                              pending_close || dialog_future.valid();
        // Ctrl+O works with or without a loaded file.
        if (!io.WantTextInput && !modal_up && io.KeyCtrl &&
            ImGui::IsKeyPressed(ImGuiKey_O, false))
            pending_dialog = Dialog::Open;
        // F1 toggles the shortcut reference; harmless anytime.
        if (!io.WantTextInput && !modal_up &&
            ImGui::IsKeyPressed(ImGuiKey_F1, false))
            show_help = !show_help;
        // Keys are also inert during a live timeline gesture: a split,
        // delete, or undo would shift segment indices under an in-flight
        // edge drag, which would silently keep trimming a different
        // segment.
        if (!io.WantTextInput && !modal_up && model &&
            !timeline.gesture_active()) {
            const bool ctrl = io.KeyCtrl, shift = io.KeyShift;
            // Alt/Super chords belong to the compositor or window manager;
            // one that leaks through must not razor or delete.
            const bool foreign_mod = io.KeyAlt || io.KeySuper;
            // Each key is checked independently, not an else-chain: two
            // keys landing in the same UI frame (easy during a seek stall)
            // must both fire, not drop the later one.
            if (ctrl && ImGui::IsKeyPressed(ImGuiKey_Z, false) && !shift) {
                if (!model->undo())
                    set_status("Nothing to undo.");
            }
            if (ctrl && ((ImGui::IsKeyPressed(ImGuiKey_Z, false) && shift) ||
                         ImGui::IsKeyPressed(ImGuiKey_Y, false))) {
                if (!model->redo())
                    set_status("Nothing to redo.");
            }
            if (ctrl && ImGui::IsKeyPressed(ImGuiKey_S, false))
                do_save();
            if (ctrl && ImGui::IsKeyPressed(ImGuiKey_E, false))
                pending_dialog = shift ? Dialog::ExportSeparate
                                       : Dialog::ExportMerged;
            if (!ctrl && !foreign_mod) {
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

        // Top row: file operations. Editing actions stay in the bottom
        // row above the timeline, where the eyes are during an edit.
        ImGui::BeginDisabled(!nfd_ok);
        if (ImGui::Button("Open..."))
            pending_dialog = Dialog::Open;
        ImGui::SetItemTooltip("Open a video (Ctrl+O)");
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(!model);
        if (ImGui::Button("Save"))
            do_save();
        ImGui::SetItemTooltip("Save the project sidecar (Ctrl+S)");
        ImGui::SameLine();
        ImGui::BeginDisabled(!nfd_ok);
        if (ImGui::Button("Export..."))
            pending_dialog = Dialog::ExportMerged;
        ImGui::SetItemTooltip(
            "Export the kept segments merged into one file (Ctrl+E)");
        ImGui::SameLine();
        if (ImGui::Button("Export Separate..."))
            pending_dialog = Dialog::ExportSeparate;
        ImGui::SetItemTooltip(
            "Export each kept segment as its own file (Ctrl+Shift+E)");
        ImGui::EndDisabled();
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Help"))
            show_help = !show_help;
        ImGui::SetItemTooltip("Keyboard and mouse reference (F1)");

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
            // Clamp to 1px: an extreme display aspect can truncate a
            // dimension to 0, and a 0-size attachment makes the FBO
            // incomplete, which is a fatal error below.
            bool resized =
                vfbo.ensure(std::max(1, static_cast<int>(sz.x * fb_scale)),
                            std::max(1, static_cast<int>(sz.y * fb_scale)));
            if (g_mpv_redraw.exchange(false) || resized) {
                mpv_opengl_fbo fbo{static_cast<int>(vfbo.fbo), vfbo.w, vfbo.h,
                                   0};
                // No flip: mpv's normal GL orientation puts the image top
                // row at V=0 here, which is exactly where ImGui::Image's
                // default UVs sample the top of the quad. (Verified with a
                // corner-marked clip; flip_y=1 showed it vertically
                // mirrored.)
                int flip_y = 0;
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
        ImGui::BeginDisabled(!model);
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
        ImGui::EndDisabled();
        // Shuttle indicator: J/K/L direction and speed. The video gives
        // no cue at a glance, and reverse at 8x looks a lot like forward
        // at 8x when the content is repetitive.
        // (also hidden when mpv paused itself, e.g. at EOF)
        if (model && shuttle_dir != 0 && !paused) {
            char shuttle_buf[32];
            std::snprintf(shuttle_buf, sizeof shuttle_buf, "%s %gx",
                          shuttle_dir < 0 ? "<<" : ">>", shuttle_speed);
            ImGui::TextColored(ImVec4(0.4f, 0.8f, 1.0f, 1.0f), "%s",
                               shuttle_buf);
            ImGui::SetItemTooltip(
                "Shuttle: J again = faster back, L again = faster "
                "forward, K or Space = stop");
            ImGui::SameLine();
        }
        // Persistent VFR indicator: the status string is transient (any
        // action feedback overwrites it), and drifting cuts deserve a
        // notice that survives the session.
        if (model && vinfo.vfr) {
            ImGui::TextColored(ImVec4(0.95f, 0.75f, 0.2f, 1.0f), "[VFR]");
            ImGui::SetItemTooltip("%s", VFR_WARNING);
            ImGui::SameLine();
        }
        if (status_error)
            ImGui::TextColored(ImVec4(0.95f, 0.4f, 0.35f, 1.0f), "%s",
                               status.c_str());
        else
            ImGui::TextUnformatted(status.c_str());
        if (model)
            timeline.draw(*model, mpv, kfs, peaks ? &*peaks : nullptr,
                          time_pos);
        else if (!load_future.valid())
            ImGui::TextDisabled("%s", NO_FILE_HINT);

        // Shortcut reference: a floating window, not a modal, so it can
        // stay open next to the timeline while learning the keys.
        if (show_help) {
            if (ImGui::Begin("Help", &show_help,
                             ImGuiWindowFlags_AlwaysAutoResize)) {
                struct Item {
                    const char *keys, *what;
                };
                auto section = [](const char *name,
                                  std::initializer_list<Item> items) {
                    ImGui::SeparatorText(name);
                    if (ImGui::BeginTable(name, 2,
                                          ImGuiTableFlags_SizingFixedFit)) {
                        for (const Item &it : items) {
                            ImGui::TableNextRow();
                            ImGui::TableNextColumn();
                            ImGui::TextUnformatted(it.keys);
                            ImGui::TableNextColumn();
                            ImGui::TextUnformatted(it.what);
                        }
                        ImGui::EndTable();
                    }
                };
                section("Playback",
                        {{"Space", "Play / pause"},
                         {"J / K / L", "Shuttle back / pause / forward "
                                       "(again: 2x, 4x, 8x)"},
                         {"Left / Right", "Step one frame"},
                         {"Shift+Left / Right", "Jump one second"},
                         {"Home / End", "Jump to start / end"},
                         {"G", "Skip-gaps preview on / off"}});
                section("Editing",
                        {{"S", "Razor split at the playhead"},
                         {"I / O", "Set in / out of the selected segment"},
                         {"Del", "Delete the selected segment"},
                         {"Shift+Del",
                          "Cancel the segment (merge into a neighbour)"},
                         {"Ctrl+Z", "Undo"},
                         {"Ctrl+Shift+Z / Ctrl+Y", "Redo"}});
                section("Timeline",
                        {{"+ / -", "Zoom in / out"},
                         {"Scroll", "Zoom at the cursor"},
                         {"\\", "Zoom to fit"},
                         {"Click ruler", "Seek (drag to scrub)"},
                         {"Click clip bar", "Select segment, jump there"},
                         {"Drag segment edge", "Trim its in / out point"}});
                section("Files",
                        {{"Ctrl+O", "Open a video"},
                         {"Ctrl+S", "Save the project sidecar"},
                         {"Ctrl+E", "Export merged"},
                         {"Ctrl+Shift+E", "Export separate files"},
                         {"F1", "This reference"}});
            }
            ImGui::End();
        }

        // Native dialog in flight: the portal dialog is its own window, so
        // keep rendering (and answering compositor pings) behind a modal
        // that blocks our UI, and apply the choice when the worker lands.
        if (dialog_future.valid()) {
            if (!ImGui::IsPopupOpen("File dialog"))
                ImGui::OpenPopup("File dialog");
            if (ImGui::BeginPopupModal("File dialog", nullptr,
                                       ImGuiWindowFlags_AlwaysAutoResize)) {
                ImGui::TextUnformatted(
                    "Waiting for the system file dialog...");
                if (dialog_future.wait_for(std::chrono::seconds(0)) ==
                    std::future_status::ready) {
                    finish_dialog(dialog_future.get());
                    ImGui::CloseCurrentPopup();
                }
                ImGui::EndPopup();
            }
        }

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
                    std::string result = export_future.get();
                    set_status(result,
                               result.rfind("Export failed", 0) == 0);
                    ImGui::CloseCurrentPopup();
                }
                ImGui::EndPopup();
            }
        }

        // Loading modal: shows the scan, allows cancelling it, and swaps
        // the loaded state in when the worker finishes.
        if (load_future.valid()) {
            if (!ImGui::IsPopupOpen("Loading"))
                ImGui::OpenPopup("Loading");
            if (ImGui::BeginPopupModal("Loading", nullptr,
                                       ImGuiWindowFlags_AlwaysAutoResize)) {
                ImGui::Text("Loading %s", loading_name.c_str());
                ImGui::TextDisabled(
                    "Probing streams, keyframes and GOP structure...");
                ImGui::BeginDisabled(load_cancel);
                if (ImGui::Button("Cancel"))
                    load_cancel = true;
                ImGui::EndDisabled();
                if (load_future.wait_for(std::chrono::seconds(0)) ==
                    std::future_status::ready) {
                    finish_load(load_future.get());
                    ImGui::CloseCurrentPopup();
                }
                ImGui::EndPopup();
            }
        }

        // Unsaved edits guard before loading another file over them.
        if (!pending_open_path.empty()) {
            if (!ImGui::IsPopupOpen("Discard changes?"))
                ImGui::OpenPopup("Discard changes?");
            if (ImGui::BeginPopupModal("Discard changes?", nullptr,
                                       ImGuiWindowFlags_AlwaysAutoResize)) {
                ImGui::Text("%s has unsaved edits.", base_name.c_str());
                if (ImGui::Button("Save and open")) {
                    try {
                        std::string p = model->save();
                        set_status(
                            "Saved " +
                            std::filesystem::path(p).filename().string());
                        begin_load(std::move(pending_open_path));
                    } catch (const std::exception &e) {
                        // Save failed: stay on the current session rather
                        // than silently dropping the edits it holds.
                        set_status(e.what(), true);
                    }
                    pending_open_path.clear();
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (ImGui::Button("Discard and open")) {
                    begin_load(std::move(pending_open_path));
                    pending_open_path.clear();
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (ImGui::Button("Cancel")) {
                    pending_open_path.clear();
                    ImGui::CloseCurrentPopup();
                }
                ImGui::EndPopup();
            }
        }

        // Unsaved edits guard on window close. Waits for cancelled work to
        // wind down first: modals here are siblings, not a stack.
        if (pending_close && !export_future.valid() &&
            !load_future.valid()) {
            if (!ImGui::IsPopupOpen("Unsaved edits"))
                ImGui::OpenPopup("Unsaved edits");
            if (ImGui::BeginPopupModal("Unsaved edits", nullptr,
                                       ImGuiWindowFlags_AlwaysAutoResize)) {
                ImGui::Text("Save your edits to %s before closing?",
                            base_name.c_str());
                if (ImGui::Button("Save")) {
                    do_save();  // on failure stays dirty and shows why
                    if (!model->dirty)
                        glfwSetWindowShouldClose(win, GLFW_TRUE);
                    pending_close = false;
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (ImGui::Button("Discard")) {
                    model->dirty = false;
                    glfwSetWindowShouldClose(win, GLFW_TRUE);
                    pending_close = false;
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (ImGui::Button("Cancel")) {
                    pending_close = false;
                    ImGui::CloseCurrentPopup();
                }
                ImGui::EndPopup();
            }
        }

        // Overwrite confirmation for export names the save dialog didn't
        // already confirm.
        if (!pending_export_target.empty()) {
            if (!ImGui::IsPopupOpen("Overwrite files?"))
                ImGui::OpenPopup("Overwrite files?");
            if (ImGui::BeginPopupModal("Overwrite files?", nullptr,
                                       ImGuiWindowFlags_AlwaysAutoResize)) {
                ImGui::TextUnformatted("This will overwrite:");
                for (const std::string &name : pending_overwrites)
                    ImGui::BulletText("%s", name.c_str());
                if (ImGui::Button("Overwrite")) {
                    start_export(pending_export_merged,
                                 std::move(pending_export_target));
                    pending_export_target.clear();
                    pending_overwrites.clear();
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (ImGui::Button("Cancel")) {
                    pending_export_target.clear();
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

        // Hand the requested dialog to the worker; pause playback so mpv
        // doesn't run on behind the system dialog.
        if (pending_dialog != Dialog::None) {
            if (nfd_ok)  // don't pause playback when no dialog can open
                set_paused(true);
            launch_dialog(pending_dialog);
            pending_dialog = Dialog::None;
        }

        // The frame budget starts once the file is in; counting scan-time
        // frames would end smoke before playback on a slow machine.
        if (smoke && model && ++frames >= 180)
            break;
    }
    // Stop still-running background work (their ffmpeg children would
    // otherwise keep the process alive long after the window is gone), and
    // join the export worker before teardown so the process doesn't linger
    // headless while ffmpeg observes the cancel.
    peaks_cancel = true;
    export_cancel = true;
    load_cancel = true;
    // Gone from the screen first: the joins below can take a moment (or,
    // with a system dialog still open, until the user dismisses it) and a
    // dead window left up reads as a hang.
    glfwHideWindow(win);
    if (export_future.valid())
        export_future.wait();
    if (load_future.valid())
        load_future.wait();
    // A dialog worker still blocked in the portal call must finish before
    // NFD_Quit tears down its dbus connection under it. (The window is
    // already hidden; the user dismisses the orphaned dialog.)
    if (dialog_future.valid())
        dialog_future.wait();

    if (smoke) {
        double mpv_duration = 0.0;
        mpv_get_property(mpv, "duration", MPV_FORMAT_DOUBLE, &mpv_duration);
        std::printf(
            "smoke: frames=%d video=%" PRId64 "x%" PRId64
            " duration=%.3f time-pos=%.3f scale=%.2f segments=%zu kfs=%zu "
            "peaks=%zu\n",
            frames, dw, dh, mpv_duration, time_pos, g_scale.load(),
            model ? model->segments.size() : size_t{0}, kfs.size(),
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
