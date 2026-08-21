// The timeline widget: a timecode ruler strip (scrubbing) above the clip
// bar (segments, gaps, selection, edge-drag trimming, keyframe ticks,
// waveform envelope, playhead). Immediate mode: everything is drawn every
// frame straight from the model. The one cached piece is the waveform's
// per-pixel-column min/max, which would otherwise rescan every bucket in
// view each frame (hundreds of thousands on a long recording).

#pragma once

#include <utility>
#include <vector>

#include <mpv/client.h>

#include "model.h"
#include "waveform.h"

class Timeline {
public:
    // Total widget height (header line + ruler + clip bar) under the
    // current style. Needs an active ImGui frame.
    static float height();

    // Lay out and handle the whole widget at the current cursor position.
    // Edits the model directly (selection, edge-drag trims) and drives mpv
    // (scrub/park seeks). `peaks` may be null while extraction runs.
    void draw(Model &model, mpv_handle *mpv, const std::vector<double> &kfs,
              const waveform::Peaks *peaks, double time_pos);

    void zoom_fit(double duration);
    // Zoom by `factor` (<1 zooms in) keeping time `t` fixed on screen.
    void zoom_at(double t, double factor, double duration);

    // The time the playhead is drawn at: the scrub/seek target while one
    // is in flight, else `time_pos`. Edits keyed to the playhead must use
    // this, or a Cut right after a click-seek lands at the old position
    // instead of the frame the user sees.
    double display_time(double time_pos) const {
        if (drag_t_ >= 0)
            return drag_t_;
        if (pending_t_ >= 0)
            return pending_t_;
        return time_pos;
    }

    // True while a mouse gesture (ruler scrub or edge drag) is in flight.
    // Model-mutating shortcuts must be ignored then: a split/delete/undo
    // would shift segment indices under the live edge drag and it would
    // silently continue trimming a different segment.
    bool gesture_active() const { return drag_t_ >= 0 || edge_seg_ >= 0; }

private:
    void set_pending(double t);  // playhead holds `t` until mpv lands there

    double start_ = 0.0, end_ = 0.0;  // visible window, seconds
    bool init_ = false;

    // Scrubbing (ruler strip)
    double drag_t_ = -1.0;     // scrub target while the mouse is down
    double last_seek_ = -1.0;  // last keyframe-seek target sent to mpv
    bool scrubbing_ = false;   // moved past the click threshold
    double pending_t_ = -1.0;  // exact-seek target mpv hasn't landed on yet
    float settle_ = 0.0f;      // seconds mpv has been idle since the seek

    // Edge-drag trimming (clip bar)
    int edge_seg_ = -1;        // segment index being trimmed, -1 when idle
    bool edge_is_in_ = false;  // trimming the in (true) or out (false) edge
    bool edge_recorded_ = false;  // this drag has checkpointed the model
    int park_target_ = -1;     // frame the playhead should park on
    int last_park_ = -1;       // park frame last actually sent to mpv

    // Waveform column cache: min/max per pixel column for the current view
    // (lo > hi marks an empty column). Rebuilt when the key fields change.
    std::vector<std::pair<int, int>> wf_cols_;
    double wf_start_ = 0.0, wf_end_ = 0.0;
    float wf_w_ = 0.0f;
    const waveform::Peaks *wf_peaks_ = nullptr;
};
