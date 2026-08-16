// Edit state: the source, its segments, and the JSON sidecar.
//
// All positions are frame numbers in source coordinates. Frames (not float
// timestamps) are the source of truth so the edit never drifts.
//
// A segment is a kept [in, out) range of the source. The timeline is a sorted
// list of non-overlapping segments. Gaps between them, and before the first /
// after the last, are the discarded regions. Keep/discard is therefore always
// derived from in/out, never stored.
//
// Sidecar format is byte-compatible with the Python implementation (see
// CLAUDE.md "Compatibility contract").

#pragma once

#include <optional>
#include <string>
#include <vector>

inline constexpr int SCHEMA_VERSION = 1;
inline constexpr size_t UNDO_LIMIT = 100;

struct Segment {
    int in_frame;
    int out_frame;  // exclusive

    int length() const { return out_frame - in_frame; }
    bool operator==(const Segment &) const = default;
};

class Model {
public:
    Model(std::string source, double fps, int total_frames);

    std::string source;
    double fps;
    int total_frames;
    std::vector<Segment> segments;
    int selected = 0;
    bool dirty = false;  // unsaved edits since load/save

    // --- undo / redo ----------------------------------------------------

    // Record the current state as an undo step. Every successful edit
    // records itself; interactive edge-dragging calls this once up front
    // instead (with record=false per move) so a whole drag undoes as one
    // step.
    void checkpoint();
    bool undo();
    bool redo();

    // --- editing --------------------------------------------------------

    const Segment *selected_segment() const;

    // Index of the segment whose kept range contains `frame`, else nullopt.
    std::optional<int> segment_at(int frame) const;

    // First kept frame at-or-after `frame` (frame itself if kept); nullopt
    // when only discarded range remains ahead.
    std::optional<int> next_kept_frame(int frame) const;

    // Last kept frame at-or-before `frame` (frame itself if kept); nullopt
    // when only discarded range remains behind.
    std::optional<int> prev_kept_frame(int frame) const;

    // Razor-split a segment at `frame` into two adjacent segments. Discards
    // nothing: the two halves stay contiguous at `frame`. Returns false if
    // the frame is not strictly inside the segment.
    bool split(int index, int frame);

    // Shift a segment's in point to `frame`. Valid only within the
    // segment's own bounds: at-or-after the previous segment's out point
    // (or 0) and strictly before this segment's out point. Out-of-range
    // frames are rejected rather than clamped, so a stray playhead can't
    // silently collapse the segment.
    bool set_in(int index, int frame, bool record = true);

    // Shift a segment's out point (exclusive) to `frame`. Valid only
    // within the segment's own bounds: strictly after this segment's in
    // point and at-or-before the next segment's in point (or the end).
    bool set_out(int index, int frame, bool record = true);

    // Cancel a segment: dissolve its boundaries into an adjacent segment.
    // The neighbour absorbs this segment's range, and any gap between
    // them, so the video stays in the timeline and nothing is discarded.
    // The inverse of split. No-op if it's the only segment.
    bool merge(int index);

    // Drop a segment entirely (its range becomes discarded).
    bool delete_segment(int index);

    // --- sidecar --------------------------------------------------------

    static std::string sidecar_path(const std::string &source);
    std::string to_json() const;

    // Writes the sidecar next to the source; returns its path.
    std::string save();

    // Restore segments from a sidecar next to the source, if present.
    // Returns false when there is none. Throws std::runtime_error on
    // anything inconsistent (wrong version, a source that doesn't match,
    // or segments that don't fit this file) rather than importing a
    // silently broken timeline; the model keeps its current segments then.
    bool load_sidecar();

private:
    struct Snapshot {
        std::vector<Segment> segments;
        int selected;
    };
    Snapshot snapshot() const { return {segments, selected}; }
    void validate(const std::vector<Segment> &segs,
                  const std::string &path) const;

    std::vector<Snapshot> undo_, redo_;
};
