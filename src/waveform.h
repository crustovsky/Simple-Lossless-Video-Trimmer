// Audio peak extraction + sidecar cache for the timeline waveform.
//
// Most cuts are made on audio cues (speech start/stop, silence, hits), so
// the timeline draws a min/max envelope of the mono-mixed audio. Peaks are
// extracted once per source with ffmpeg and cached in a small binary
// sidecar next to it (recording.mp4 -> recording.mp4.peaks); the cache
// records the source's size and mtime and is silently regenerated when
// stale. It's a cache, not user data, so unlike the edit sidecar it fails
// soft.
//
// The cache format is byte-compatible with the Python implementation
// (magic "SLVTPK01", little-endian header; see CLAUDE.md "Compatibility
// contract").

#pragma once

#include <atomic>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace waveform {

inline constexpr int PEAKS_PER_SECOND = 50;  // ~1.4 MB for a 2 h recording

struct Peaks {
    int pps;  // peak buckets per second of audio
    std::vector<int8_t> mins;  // one int8 per bucket
    std::vector<int8_t> maxs;
};

std::string peaks_path(const std::string &source);

// Decode the first audio stream to mono PCM and bucket min/max peaks.
// Throws std::runtime_error when ffmpeg fails (e.g. no audio stream) or
// when *cancel became true (the ffmpeg child is terminated).
Peaks extract(const std::string &source, int pps = PEAKS_PER_SECOND,
              const std::atomic<bool> *cancel = nullptr);

void save(const std::string &source, const Peaks &peaks);

// Cached peaks, or nullopt when absent/stale/corrupt (regenerate then).
std::optional<Peaks> load(const std::string &source);

// Load cached peaks or extract-and-cache them. `cancel` aborts a running
// extraction (nothing is cached then; the next run redoes it).
Peaks get(const std::string &source,
          const std::atomic<bool> *cancel = nullptr);

}  // namespace waveform
