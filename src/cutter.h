// ffprobe inspection, copy-vs-reencode planning, and ffmpeg export.
//
// Positions arrive as source frame numbers and are converted to timestamps
// here. Keyframe times drive the smart-render decision only; the UI never
// snaps to them.
//
// The export findings this encodes (frame-count bounding, the MPEG-TS
// concat: splice, colour/rotation preservation, the open-GOP fallback) are
// documented in CLAUDE.md "Export pipeline findings"; keep them intact.

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "model.h"

namespace cutter {

struct VideoInfo {
    double fps = 0.0;
    int total_frames = 0;
    double duration = 0.0;
    std::string vcodec;
    std::optional<std::string> acodec;
    std::optional<std::string> pix_fmt;
    std::optional<std::string> color_range;
    std::optional<std::string> color_space;
    std::optional<std::string> color_primaries;
    std::optional<std::string> color_transfer;
    std::optional<int> rotation;  // display rotation in degrees (e.g. -90)
    bool vfr = false;    // variable frame rate: frame<->time mapping drifts
    bool open_gop = false;  // set by the loader via is_open_gop()
    std::optional<int64_t> bit_rate;  // video stream bitrate, bits/s
    std::string container;  // ffprobe format_name, e.g. "mpegts"
    double video_start = 0.0;  // timestamp of the first video frame, seconds
    // Streams the export leaves out (it carries the first video stream
    // and the audio), e.g. "1 data, 2 subtitle"; empty when none.
    std::string dropped_streams;
};

struct Part {
    double start;  // seek position, seconds
    int frames;    // exact number of frames to write
    bool reencode;
    bool operator==(const Part &) const = default;
};

// Thrown when an in-flight export is aborted via its cancel flag.
class ExportCancelled : public std::runtime_error {
public:
    ExportCancelled() : std::runtime_error("export cancelled") {}
};

// Thrown when a load-time scan is aborted via its cancel flag.
class LoadCancelled : public std::runtime_error {
public:
    LoadCancelled() : std::runtime_error("load cancelled") {}
};

using Progress =
    std::function<void(int done, int total, const std::string &label)>;

// Read fps, frame count, duration, codecs, colour and rotation. Colour and
// rotation matter for export: re-encoded head/tail parts must be tagged
// like the source (and not be silently downconverted or auto-rotated), or
// the spliced result shifts colour and flips orientation. `cancel` as in
// keyframes() (relevant when the source hangs, e.g. a dead mount).
VideoInfo probe(const std::string &source,
                const std::atomic<bool> *cancel = nullptr);

// Sorted keyframe (I-frame) presentation timestamps, in seconds. Reads
// packet flags rather than decoding, but still touches every packet, so
// it takes seconds on hour-long files; run it off the UI thread and pass
// `cancel` (throws LoadCancelled when it fires).
std::vector<double> keyframes(const std::string &source,
                              const std::atomic<bool> *cancel = nullptr);

// Split a kept [in, out) range into copy/reencode parts. Stream-copy the
// run between the first keyframe at-or-after `in` and the last keyframe
// at-or-before `out`; re-encode only the short head and tail outside that
// run. If no keyframe lies inside the range, the whole (short) range is
// re-encoded. Every part is bounded by an exact frame count, so the
// spliced result is frame-accurate despite B-frame reordering.
std::vector<Part> plan_segment(int in_frame, int out_frame, double fps,
                               const std::vector<double> &kfs);

// MPEG transport and program streams (.ts/.m2ts, .mpg/.vob) have no seek
// index: ffmpeg guesses a byte position, and both re-encoded and copied
// parts then start on some nearby keyframe instead of the requested
// frame. They are refused; the same streams cut exactly once remuxed.
bool seeks_imprecisely(const VideoInfo &info);
inline constexpr const char *IMPRECISE_SOURCE_ERROR =
    "MPEG-TS/PS recordings (.ts, .m2ts, .mpg) can't be cut frame-exactly: "
    "ffmpeg seeks them imprecisely. Remux first: "
    "ffmpeg -i in.ts -c copy out.mkv";

// Fail loudly if the source can't go through the frame-exact TS splice.
void assert_supported(const VideoInfo &info);

// Whether the stream uses open GOPs, which can't be copy-spliced cleanly.
// The caller stores the result in VideoInfo.open_gop at load time; the
// scan decodes ~12s of headers, too slow to re-run on every export. For
// open-GOP sources the export re-encodes whole segments instead.
bool is_open_gop(const std::string &source, const std::string &vcodec,
                 const std::atomic<bool> *cancel = nullptr);

// The paths export_separate will write: <basename>_NNN<ext> in out_dir.
// Exposed so the UI can warn about existing files before starting.
std::vector<std::string> separate_output_paths(const std::string &source,
                                               int n_segments,
                                               const std::string &out_dir);

// One output file per kept segment. Returns the written paths.
// progress(done, total, label) reports frames rendered; setting *cancel
// aborts the export, terminating any ffmpeg run in flight.
std::vector<std::string> export_separate(
    const std::string &source, const std::vector<Segment> &segments,
    const VideoInfo &info, std::vector<double> kfs, const std::string &out_dir,
    const Progress &progress = nullptr,
    const std::atomic<bool> *cancel = nullptr);

// All kept segments concatenated into one file. Gaps are simply absent.
std::string export_merged(const std::string &source,
                          const std::vector<Segment> &segments,
                          const VideoInfo &info, std::vector<double> kfs,
                          const std::string &out_path,
                          const Progress &progress = nullptr,
                          const std::atomic<bool> *cancel = nullptr);

}  // namespace cutter
