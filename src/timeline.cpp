#include "timeline.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <optional>

#include <imgui.h>

namespace {

void fmt_time(double t, char *buf, size_t n) {
    if (t < 0)
        t = 0;
    // Round to whole milliseconds first; deriving h/m by truncation while
    // %f rounds the seconds would show 0:00:60.000 at minute boundaries.
    long ms = std::lround(t * 1000.0);
    std::snprintf(buf, n, "%ld:%02ld:%06.3f", ms / 3600000, ms / 60000 % 60,
                  static_cast<double>(ms % 60000) / 1000.0);
}

void mpv_seek(mpv_handle *mpv, double t, const char *flags) {
    char ts[32];
    std::snprintf(ts, sizeof ts, "%.6f", t);
    const char *cmd[] = {"seek", ts, flags, nullptr};
    mpv_command_async(mpv, 0, cmd);
}

float ruler_height() { return ImGui::GetTextLineHeight() + 6.0f; }
float bar_height() { return ImGui::GetFrameHeight() * 2.2f; }

}  // namespace

float Timeline::height() {
    return ImGui::GetTextLineHeightWithSpacing() + ruler_height() +
           bar_height();
}

void Timeline::set_pending(double t) {
    pending_t_ = t;
    settle_ = 0.0f;
}

void Timeline::zoom_fit(double duration) {
    start_ = 0.0;
    end_ = std::max(duration, 0.001);
    init_ = true;
}

void Timeline::zoom_at(double t, double factor, double duration) {
    double span = end_ - start_;
    double min_span = std::min(duration, 0.1);
    double ns = std::clamp(span * factor, min_span, duration);
    start_ = std::clamp(t - (t - start_) * (ns / span), 0.0, duration - ns);
    end_ = start_ + ns;
}

void Timeline::draw(Model &m, mpv_handle *mpv, const std::vector<double> &kfs,
                    const waveform::Peaks *peaks, double time_pos) {
    const double fps = m.fps;
    const double duration = fps > 0 ? m.total_frames / fps : 0.0;
    if (duration <= 0) {
        ImGui::TextUnformatted("loading...");
        return;
    }
    if (!init_)
        zoom_fit(duration);

    ImGuiIO &io = ImGui::GetIO();
    ImDrawList *dl = ImGui::GetWindowDrawList();

    char cur[32], total[32];
    fmt_time(time_pos, cur, sizeof cur);
    fmt_time(duration, total, sizeof total);
    ImGui::Text("%s / %s  (zoom %.1fx)", cur, total,
                duration / (end_ - start_));

    // Clamped: a collapsed window would give InvisibleButton a zero/negative
    // size (ImGui asserts) and divide by zero in the x<->t mapping.
    const float w = std::max(ImGui::GetContentRegionAvail().x, 1.0f);
    const float ruler_h = ruler_height();
    const float bar_h = bar_height();
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                        ImVec2(ImGui::GetStyle().ItemSpacing.x, 0.0f));
    const ImVec2 top = ImGui::GetCursorScreenPos();
    double span = end_ - start_;
    auto to_x = [&](double t) {
        return top.x + static_cast<float>((t - start_) / span * w);
    };
    auto to_t = [&](float x) { return start_ + (x - top.x) / w * span; };
    auto mouse_t = [&] {
        return std::clamp(to_t(io.MousePos.x), 0.0, duration);
    };

    // ---- wheel zoom over the whole widget ----------------------------
    // Handled before the ruler/clip-bar buttons so a seek issued in the
    // same frame as a wheel tick uses the post-zoom x-to-time mapping.
    // Not during an edge drag: the trim follows mouse x, and a zoom that
    // clamps at the clip bounds shifts the mapping, silently re-trimming
    // the grabbed edge. IsWindowHovered keeps a popup or modal above the
    // strip from zooming the timeline underneath it.
    const ImVec2 widget_max(top.x + w, top.y + ruler_h + bar_h);
    if (io.MouseWheel != 0.0f && edge_seg_ < 0 && ImGui::IsWindowHovered() &&
        ImGui::IsMouseHoveringRect(top, widget_max, false)) {
        zoom_at(mouse_t(), std::pow(1.3, -io.MouseWheel), duration);
        span = end_ - start_;
    }

    // A popup/modal opening mid-gesture must end the gesture: the scrub
    // and edge-drag continuation below read raw mouse state, which a modal
    // does not block, so without this they keep editing behind it.
    const bool blocked = ImGui::IsPopupOpen(
        "", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);

    // ---- ruler strip: scrubbing --------------------------------------
    // One exact seek on press (show the clicked frame immediately), fast
    // keyframe seeks once an actual drag starts, exact re-land on release.
    ImGui::InvisibleButton("ruler", ImVec2(w, ruler_h));
    if (ImGui::IsItemActivated()) {
        double t = mouse_t();
        mpv_seek(mpv, t, "absolute+exact");
        set_pending(t);
    }
    if (ImGui::IsItemActive() && !blocked) {
        double t = mouse_t();
        drag_t_ = t;
        if (!scrubbing_ &&
            ImGui::IsMouseDragging(ImGuiMouseButton_Left, 3.0f))
            scrubbing_ = true;
        if (scrubbing_ &&
            (last_seek_ < 0 ||
             std::abs(t - last_seek_) / span * w >= 1.0)) {  // moved >= 1px
            // Gate on mpv being idle so the newest target wins:
            // unconditional seeks queue up behind slow decodes and the
            // picture lags the mouse in bursts (whole seconds on long
            // GOPs). Skipped targets are fine; the drag re-lands here
            // every frame and the release below seeks exactly.
            int seeking = 0;
            mpv_get_property(mpv, "seeking", MPV_FORMAT_FLAG, &seeking);
            if (!seeking) {
                mpv_seek(mpv, t, "absolute+keyframes");
                last_seek_ = t;
            }
        }
    } else if (drag_t_ >= 0) {
        if (scrubbing_) {
            mpv_seek(mpv, drag_t_, "absolute+exact");
            set_pending(drag_t_);
        }
        drag_t_ = -1.0;
        last_seek_ = -1.0;
        scrubbing_ = false;
    }

    // ---- clip bar: selection + edge-drag trimming --------------------
    const ImVec2 bar_p = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("clipbar", ImVec2(w, bar_h));
    ImGui::PopStyleVar();
    const ImVec2 bar_max(bar_p.x + w, bar_p.y + bar_h);
    bool bar_hovered = ImGui::IsItemHovered();

    // Edge hit test: edges within 6px, preferring the edge whose own side
    // the cursor is on (right of an in edge, left of an out edge), then
    // the nearest. Matches the Python _edge_hit; at a shared razor
    // boundary the cursor's side therefore picks which segment trims.
    int hit_seg = -1;
    bool hit_in = false;
    if (bar_hovered && edge_seg_ < 0) {
        const float mx = io.MousePos.x;
        auto best = std::make_pair(true, 7.0f);  // (not own side, distance)
        for (size_t i = 0; i < m.segments.size(); i++) {
            const Segment &s = m.segments[i];
            const struct {
                int frame;
                bool is_in;
            } edges[2] = {{s.in_frame, true}, {s.out_frame, false}};
            for (const auto &e : edges) {
                float x = to_x(e.frame / fps);
                float d = std::abs(mx - x);
                if (d > 6.5f)
                    continue;
                bool own = e.is_in ? mx >= x : mx <= x;
                if (std::make_pair(!own, d) < best) {
                    best = {!own, d};
                    hit_seg = static_cast<int>(i);
                    hit_in = e.is_in;
                }
            }
        }
    }

    if (ImGui::IsItemActivated()) {
        if (hit_seg >= 0) {
            edge_seg_ = hit_seg;
            edge_is_in_ = hit_in;
            edge_recorded_ = false;
            m.selected = hit_seg;
            park_target_ = -1;
            last_park_ = -1;
        } else {
            double t = mouse_t();
            int f = std::clamp(static_cast<int>(std::lround(t * fps)), 0,
                               m.total_frames - 1);
            if (std::optional<int> idx = m.segment_at(f))
                m.selected = *idx;
            // Clicking the clip bar also jumps the playhead there, like
            // the ruler (an edge click must not: it grabs the edge).
            mpv_seek(mpv, t, "absolute+exact");
            set_pending(t);
        }
    }
    // The model can change under a live drag (the undo/delete keys still
    // run); a stale index must not deref out of bounds. Abort the drag.
    if (edge_seg_ >= static_cast<int>(m.segments.size())) {
        edge_seg_ = -1;
        park_target_ = -1;
        last_park_ = -1;
    }
    if (edge_seg_ >= 0) {
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left) || blocked) {
            // Release: guarantee the final boundary frame is shown even if
            // the in-flight gate below swallowed the last park.
            if (park_target_ >= 0 && park_target_ != last_park_) {
                mpv_seek(mpv, park_target_ / fps, "absolute+exact");
                set_pending(park_target_ / fps);
            }
            edge_seg_ = -1;
            park_target_ = -1;
            last_park_ = -1;
        } else if (ImGui::IsMouseDragging(ImGuiMouseButton_Left, 3.0f)) {
            // No trim until the mouse actually drags: a plain click near
            // an edge only selects; snapping the edge to the clicked x
            // would move it by up to 6px worth of frames (many, zoomed
            // out). The drag test is sticky for the rest of the hold once
            // passed.
            Segment &s = m.segments[edge_seg_];
            int f = static_cast<int>(std::lround(mouse_t() * fps));
            // Checkpoint lazily on the first actual change, so a no-move
            // edge click records no undo step; the whole drag then undoes
            // as one.
            auto record_once = [&] {
                if (!edge_recorded_) {
                    m.checkpoint();
                    edge_recorded_ = true;
                }
            };
            if (edge_is_in_) {
                int lower =
                    edge_seg_ > 0 ? m.segments[edge_seg_ - 1].out_frame : 0;
                f = std::clamp(f, lower, s.out_frame - 1);
                if (f != s.in_frame) {
                    record_once();
                    m.set_in(edge_seg_, f, false);
                    park_target_ = f;
                }
            } else {
                int upper = edge_seg_ + 1 < static_cast<int>(m.segments.size())
                                ? m.segments[edge_seg_ + 1].in_frame
                                : m.total_frames;
                f = std::clamp(f, s.in_frame + 1, upper);
                if (f != s.out_frame) {
                    record_once();
                    m.set_out(edge_seg_, f, false);
                    park_target_ = f - 1;  // the last frame being kept
                }
            }
            // Exact seeks decode from the previous keyframe, so a fast drag
            // could queue more of them than mpv can serve. Send one only when
            // mpv is idle (latest target wins); the release above guarantees
            // the final boundary frame is always shown.
            if (park_target_ >= 0 && park_target_ != last_park_) {
                int seeking = 0;
                mpv_get_property(mpv, "seeking", MPV_FORMAT_FLAG, &seeking);
                if (!seeking) {
                    mpv_seek(mpv, park_target_ / fps, "absolute+exact");
                    set_pending(park_target_ / fps);
                    last_park_ = park_target_;
                }
            }
        }
    }
    if (hit_seg >= 0 || edge_seg_ >= 0)
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);

    // ---- drawing -----------------------------------------------------
    dl->PushClipRect(top, bar_max, true);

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
    for (double t = std::ceil(start_ / step) * step; t <= end_; t += step) {
        float x = to_x(t);
        dl->AddLine(ImVec2(x, top.y + ruler_h - 5), ImVec2(x, top.y + ruler_h),
                    tick_col);
        char label[32];
        fmt_time(t, label, sizeof label);
        label[std::strlen(label) - 4] = '\0';  // drop .mmm on the ruler
        dl->AddText(ImVec2(x + 3, top.y), tick_col, label);
    }

    // Clip bar: gaps are the background, kept segments sit on top.
    dl->AddRectFilled(bar_p, bar_max,
                      ImGui::GetColorU32(ImGuiCol_FrameBg, 0.5f));
    ImU32 seg_col = ImGui::GetColorU32(ImGuiCol_Button);
    ImU32 seg_sel = ImGui::GetColorU32(ImGuiCol_ButtonHovered);
    ImU32 border = ImGui::GetColorU32(ImGuiCol_Border);
    for (size_t i = 0; i < m.segments.size(); i++) {
        const Segment &s = m.segments[i];
        float x0 = to_x(s.in_frame / fps);
        float x1 = to_x(s.out_frame / fps);
        if (x1 < bar_p.x || x0 > bar_max.x)
            continue;
        bool sel = static_cast<int>(i) == m.selected;
        dl->AddRectFilled(ImVec2(x0, bar_p.y), ImVec2(x1, bar_max.y),
                          sel ? seg_sel : seg_col);
        dl->AddRect(ImVec2(x0, bar_p.y), ImVec2(x1, bar_max.y), border);
    }

    // Waveform envelope, translucent, across segments and gaps alike.
    // The per-column min/max scan touches every bucket in view (hundreds of
    // thousands on a long recording), so it is cached against the view and
    // recomputed only when the view or the peaks change.
    if (peaks && !peaks->mins.empty()) {
        const int cols = static_cast<int>(w);
        if (peaks != wf_peaks_ || start_ != wf_start_ || end_ != wf_end_ ||
            w != wf_w_) {
            wf_cols_.assign(cols, {127, -128});
            for (int px = 0; px < cols; px++) {
                double t0 = start_ + px / static_cast<double>(w) * span;
                double t1 = start_ + (px + 1) / static_cast<double>(w) * span;
                long b0 =
                    std::max(0L, std::lround(std::floor(t0 * peaks->pps)));
                long b1 = std::min(static_cast<long>(peaks->mins.size()),
                                   std::lround(std::ceil(t1 * peaks->pps)));
                for (long b = b0; b < b1; b++) {
                    auto &[lo, hi] = wf_cols_[px];
                    lo = std::min(lo, static_cast<int>(peaks->mins[b]));
                    hi = std::max(hi, static_cast<int>(peaks->maxs[b]));
                }
            }
            wf_peaks_ = peaks;
            wf_start_ = start_;
            wf_end_ = end_;
            wf_w_ = w;
        }
        ImU32 wf_col = ImGui::GetColorU32(ImGuiCol_Text, 0.30f);
        float mid = bar_p.y + bar_h * 0.5f;
        float amp = bar_h * 0.5f - 2.0f;
        for (int px = 0; px < cols; px++) {
            auto [lo, hi] = wf_cols_[px];
            if (lo > hi)
                continue;
            float x = top.x + px + 0.5f;
            dl->AddLine(ImVec2(x, mid - hi * amp / 127.0f),
                        ImVec2(x, mid - lo * amp / 127.0f), wf_col, 1.0f);
        }
    }

    // Keyframe ticks along the bottom of the clip bar.
    ImU32 kf_col = ImGui::GetColorU32(ImGuiCol_Text, 0.4f);
    for (double k : kfs) {
        if (k < start_ || k > end_)
            continue;
        float x = to_x(k);
        dl->AddLine(ImVec2(x, bar_max.y - 5), ImVec2(x, bar_max.y - 1),
                    kf_col);
    }

    // Playhead across ruler + bar. While scrubbing it tracks the mouse;
    // after a seek it holds on the target until mpv lands there, so it
    // never flashes through intermediate positions.
    // Clamped: with keep-open, mpv can report time-pos a hair past
    // total_frames/fps at EOF, which would push the playhead off the view.
    double head = std::min(display_time(time_pos), duration);
    if (drag_t_ < 0 && pending_t_ >= 0) {
        int seeking = 0;
        mpv_get_property(mpv, "seeking", MPV_FORMAT_FLAG, &seeking);
        // Normally cleared when mpv lands near the target. The idle-time
        // backstop covers the case where it never does (target clamped at
        // EOF, or some other seek superseded ours): a stale hold would pin
        // the playhead forever. Wall-clock, not frames, so display refresh
        // rate doesn't shrink the window; it must outlast the dispatch gap
        // before an async seek starts reporting seeking=true.
        if (seeking)
            settle_ = 0.0f;
        else if (std::abs(time_pos - pending_t_) < 0.5 ||
                 (settle_ += io.DeltaTime) > 0.5f)
            pending_t_ = -1.0;
    }
    if (head >= start_ && head <= end_) {
        float x = to_x(head);
        ImU32 col = IM_COL32(230, 60, 60, 255);
        dl->AddLine(ImVec2(x, top.y), ImVec2(x, bar_max.y), col, 2.0f);
        dl->AddTriangleFilled(ImVec2(x - 5, top.y), ImVec2(x + 5, top.y),
                              ImVec2(x, top.y + 6), col);
    }
    dl->PopClipRect();
}
