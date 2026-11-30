#include "waveform.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <stdexcept>

#include <sys/stat.h>

#include "paths.h"
#include "subprocess.h"

namespace waveform {

namespace {

// Header layout (matches the Python app's struct "<8sHIQQ", packed
// little-endian): magic, u16 pps, u32 bucket count, u64 source size,
// u64 source mtime_ns.
constexpr char MAGIC[8] = {'S', 'L', 'V', 'T', 'P', 'K', '0', '1'};
constexpr size_t HEADER_SIZE = 8 + 2 + 4 + 8 + 8;

void put_le(std::string &out, uint64_t v, int bytes) {
    for (int i = 0; i < bytes; i++)
        out.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
}

uint64_t get_le(const char *p, int bytes) {
    uint64_t v = 0;
    for (int i = 0; i < bytes; i++)
        v |= static_cast<uint64_t>(static_cast<uint8_t>(p[i])) << (8 * i);
    return v;
}

struct SourceStat {
    uint64_t size;
    uint64_t mtime_ns;
};

std::optional<SourceStat> stat_source(const std::string &source) {
    struct stat st{};
    if (stat(source.c_str(), &st) != 0)
        return std::nullopt;
    // st_mtim gives nanoseconds on Linux, matching Python's st_mtime_ns.
    // (The Windows port needs an equivalent-precision stat.)
    return SourceStat{static_cast<uint64_t>(st.st_size),
                      static_cast<uint64_t>(st.st_mtim.tv_sec) * 1000000000ull +
                          static_cast<uint64_t>(st.st_mtim.tv_nsec)};
}

}  // namespace

std::string peaks_path(const std::string &source) {
    return source + ".peaks";
}

Peaks extract(const std::string &source, int pps,
              const std::atomic<bool> *cancel) {
    // 8 kHz at the default pps; buckets divide the rate exactly.
    int rate = pps * 160;
    int per_bucket = rate / pps;
    Peaks peaks{pps, {}, {}};
    std::string pending;

    auto flush_bucket = [&](const int16_t *samples, size_t count) {
        int16_t lo = samples[0], hi = samples[0];
        for (size_t i = 1; i < count; i++) {
            lo = std::min(lo, samples[i]);
            hi = std::max(hi, samples[i]);
        }
        peaks.mins.push_back(static_cast<int8_t>(lo >> 8));
        peaks.maxs.push_back(static_cast<int8_t>(hi >> 8));
    };

    // s16le samples; we read them via memcpy assuming a little-endian host
    // (true on every platform this targets).
    auto on_data = [&](std::string_view chunk) {
        pending.append(chunk);
        size_t bucket_bytes = 2 * static_cast<size_t>(per_bucket);
        size_t whole = pending.size() / bucket_bytes * bucket_bytes;
        std::vector<int16_t> samples(whole / 2);
        std::memcpy(samples.data(), pending.data(), whole);
        pending.erase(0, whole);
        for (size_t i = 0; i < samples.size(); i += per_bucket)
            flush_bucket(&samples[i], per_bucket);
    };

    bool was_cancelled = false;
    subprocess::RunResult r = subprocess::run_sink(
        {
            paths::binary_path("ffmpeg"), "-v", "error",
            "-i", source, "-map", "0:a:0",
            "-ac", "1", "-ar", std::to_string(rate), "-f", "s16le", "-",
        },
        on_data, cancel, &was_cancelled);
    if (was_cancelled)
        throw std::runtime_error("Peak extraction cancelled");
    if (pending.size() >= 2) {  // trailing partial bucket
        std::vector<int16_t> samples(pending.size() / 2);
        std::memcpy(samples.data(), pending.data(), samples.size() * 2);
        flush_bucket(samples.data(), samples.size());
    }
    if (r.status != 0)
        throw std::runtime_error("Peak extraction failed for " + source +
                                 ":\n" + r.err);
    return peaks;
}

void save(const std::string &source, const Peaks &peaks) {
    std::optional<SourceStat> st = stat_source(source);
    if (!st)
        throw std::runtime_error("Cannot stat " + source);
    std::string header;
    header.append(MAGIC, sizeof MAGIC);
    put_le(header, static_cast<uint64_t>(peaks.pps), 2);
    put_le(header, peaks.mins.size(), 4);
    put_le(header, st->size, 8);
    put_le(header, st->mtime_ns, 8);

    std::ofstream f(peaks_path(source), std::ios::binary);
    f.write(header.data(), static_cast<std::streamsize>(header.size()));
    f.write(reinterpret_cast<const char *>(peaks.mins.data()),
            static_cast<std::streamsize>(peaks.mins.size()));
    f.write(reinterpret_cast<const char *>(peaks.maxs.data()),
            static_cast<std::streamsize>(peaks.maxs.size()));
    if (!f.good())
        throw std::runtime_error("Failed writing " + peaks_path(source));
}

std::optional<Peaks> load(const std::string &source) {
    std::optional<SourceStat> st = stat_source(source);
    if (!st)
        return std::nullopt;
    std::ifstream f(peaks_path(source), std::ios::binary);
    if (!f)
        return std::nullopt;
    char header[HEADER_SIZE];
    if (!f.read(header, sizeof header))
        return std::nullopt;
    if (std::memcmp(header, MAGIC, sizeof MAGIC) != 0 ||
        get_le(header + 14, 8) != st->size ||
        get_le(header + 22, 8) != st->mtime_ns)
        return std::nullopt;
    int pps = static_cast<int>(get_le(header + 8, 2));
    size_t count = get_le(header + 10, 4);
    // Check the payload really is 2*count bytes before allocating: the
    // count field can be corrupt while magic/size/mtime still match, and
    // a garbage value would otherwise trigger a multi-GB allocation (the
    // opposite of failing soft).
    f.seekg(0, std::ios::end);
    std::streamoff fsize = f.tellg();
    if (fsize < 0 || static_cast<uint64_t>(fsize) !=
                         sizeof header + 2 * static_cast<uint64_t>(count))
        return std::nullopt;
    f.seekg(sizeof header, std::ios::beg);
    Peaks peaks{pps, std::vector<int8_t>(count), std::vector<int8_t>(count)};
    if (!f.read(reinterpret_cast<char *>(peaks.mins.data()),
                static_cast<std::streamsize>(count)) ||
        !f.read(reinterpret_cast<char *>(peaks.maxs.data()),
                static_cast<std::streamsize>(count)))
        return std::nullopt;
    return peaks;
}

Peaks get(const std::string &source, const std::atomic<bool> *cancel) {
    if (std::optional<Peaks> cached = load(source))
        return *cached;
    Peaks peaks = extract(source, PEAKS_PER_SECOND, cancel);
    // The cache is an optimisation: a recording on a read-only mount
    // still gets its waveform, it just re-extracts next time.
    try {
        save(source, peaks);
    } catch (const std::exception &) {
    }
    return peaks;
}

}  // namespace waveform
