#include "cutter.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <map>
#include <set>
#include <sstream>

#include <stdlib.h>  // mkdtemp

#include <nlohmann/json.hpp>

#include "paths.h"
#include "subprocess.h"

using nlohmann::json;
namespace fs = std::filesystem;

namespace cutter {

namespace {

// Encoder to use when a part must be re-encoded, keyed by the source codec
// so the re-encoded head/tail stay concat-compatible with the copied body.
std::optional<std::string> video_encoder(const std::string &codec) {
    if (codec == "h264") return "libx264";
    if (codec == "hevc") return "libx265";
    if (codec == "vp9") return "libvpx-vp9";
    if (codec == "av1") return "libaom-av1";
    if (codec == "mpeg4") return "mpeg4";
    if (codec == "mpeg1video") return "mpeg1video";
    if (codec == "mpeg2video") return "mpeg2video";
    return std::nullopt;
}

std::string audio_encoder(const std::string &codec) {
    if (codec == "aac") return "aac";
    if (codec == "mp3") return "libmp3lame";
    if (codec == "opus") return "libopus";
    if (codec == "vorbis") return "libvorbis";
    if (codec == "ac3") return "ac3";
    if (codec == "flac") return "flac";
    return codec;
}

// Codecs the MPEG-TS intermediate container can carry. The splice routes
// every part through .ts because TS preserves timestamp continuity across
// the copy/re-encode joins (the concat demuxer produces duplicate DTS
// there).
const std::set<std::string> TS_VIDEO = {"h264", "hevc", "mpeg2video",
                                        "mpeg1video"};
const std::set<std::string> TS_AUDIO = {"aac", "ac3", "eac3", "mp3", "mp2"};

std::string strip(const std::string &s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos)
        return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::string run_checked(const std::vector<std::string> &cmd,
                        const std::atomic<bool> *cancel = nullptr) {
    bool cancelled = false;
    subprocess::RunResult r =
        subprocess::run_streaming(cmd, nullptr, cancel, &cancelled);
    if (cancelled)
        throw LoadCancelled();
    if (r.status != 0)
        throw std::runtime_error("Command failed (" +
                                 std::to_string(r.status) + "): " +
                                 subprocess::join(cmd) + "\n" + strip(r.err));
    return r.out;
}

// Run an ffmpeg render so it can be cancelled mid-flight. Adds
// `-progress pipe:1` so ffmpeg reports on stdout as it goes: each report
// is a chance to notice `cancel` and terminate the process (a long
// re-encode is no longer un-interruptible), and on_frame(n) gets the video
// frames written so far for fine-grained progress (stream copies don't
// count frames; they just finish fast).
void run_ffmpeg(std::vector<std::string> cmd, const std::atomic<bool> *cancel,
                const std::function<void(int)> &on_frame) {
    cmd.insert(cmd.begin() + 1, {"-progress", "pipe:1", "-nostats"});
    auto on_line = [&](std::string_view line) {
        if (on_frame && line.starts_with("frame=")) {
            int f = 0;
            std::string_view v = line.substr(6);
            if (std::from_chars(v.begin(), v.end(), f).ec == std::errc{})
                on_frame(f);
        }
    };
    bool cancelled = false;
    subprocess::RunResult r =
        subprocess::run_streaming(cmd, on_line, cancel, &cancelled);
    if (cancelled)
        throw ExportCancelled();
    if (r.status != 0)
        throw std::runtime_error("Command failed (" +
                                 std::to_string(r.status) + "): " +
                                 subprocess::join(cmd) + "\n" + strip(r.err));
}

double parse_rate(const std::string &s) {
    size_t slash = s.find('/');
    try {
        if (slash == std::string::npos)
            return std::stod(s);
        double num = std::stod(s.substr(0, slash));
        double den = std::stod(s.substr(slash + 1));
        return den != 0.0 ? num / den : 0.0;
    } catch (const std::exception &) {
        return 0.0;
    }
}

bool all_digits(const std::string &s) {
    return !s.empty() &&
           std::all_of(s.begin(), s.end(),
                       [](unsigned char c) { return std::isdigit(c); });
}

std::string fmt_seconds(double t) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.6f", t);
    return buf;
}

// ffmpeg codec args for a re-encoded part, matched to the source codec.
std::vector<std::string> encode_args(const VideoInfo &info) {
    std::optional<std::string> venc = video_encoder(info.vcodec);
    if (!venc)
        throw std::runtime_error(
            "Don't know how to re-encode source video codec '" + info.vcodec +
            "'.");
    std::vector<std::string> args = {"-c:v", *venc};
    if (*venc == "libx264" || *venc == "libx265") {
        args.insert(args.end(), {"-crf", "18", "-preset", "medium"});
        // CRF 18 can spike far above the source rate on hard content; cap
        // re-encoded heads/tails near the source bitrate (VBV) so they
        // don't dwarf the stream-copied body they splice into.
        if (info.bit_rate)
            args.insert(args.end(),
                        {"-maxrate",
                         std::to_string(static_cast<int64_t>(*info.bit_rate * 1.5)),
                         "-bufsize",
                         std::to_string(static_cast<int64_t>(*info.bit_rate * 3))});
    } else if (*venc == "mpeg1video" || *venc == "mpeg2video") {
        // No CRF for the MPEG encoders; a fixed low quantizer is the
        // near-transparent equivalent.
        args.insert(args.end(), {"-q:v", "2"});
    }
    // Match the source's pixel format and colour so re-encoded parts splice
    // seamlessly with the copied body (otherwise 10-bit/HDR sources get
    // downconverted to 8-bit and lose their colour tags).
    if (info.pix_fmt)
        args.insert(args.end(), {"-pix_fmt", *info.pix_fmt});
    if (info.color_primaries)
        args.insert(args.end(), {"-color_primaries", *info.color_primaries});
    if (info.color_transfer)
        args.insert(args.end(), {"-color_trc", *info.color_transfer});
    if (info.color_space)
        args.insert(args.end(), {"-colorspace", *info.color_space});
    if (info.color_range)
        args.insert(args.end(), {"-color_range", *info.color_range});
    if (info.acodec)
        args.insert(args.end(), {"-c:a", audio_encoder(*info.acodec)});
    return args;
}

// Render one part to an MPEG-TS intermediate. Input -ss seeks to (and
// decodes-and-discards from) the prior keyframe, so the start is
// frame-accurate for re-encodes and lands exactly on the keyframe for
// copies. -frames:v bounds the output by an exact frame count;
// duration-based cuts overshoot by a frame or two under B-frame
// reordering, which would double-count frames across a splice boundary.
// The source timestamp of the first video packet a stream copy seeked to
// `seek` would write: one packet through -copyts, read back from framecrc.
std::optional<double> copy_landing(const std::string &source, double seek,
                                   const std::atomic<bool> *cancel) {
    bool cancelled = false;
    subprocess::RunResult r = subprocess::run_streaming(
        {paths::binary_path("ffmpeg"), "-v", "error", "-ss",
         fmt_seconds(seek), "-i", source, "-map", "0:v:0", "-c", "copy",
         "-copyts", "-frames:v", "1", "-f", "framecrc", "-"},
        nullptr, cancel, &cancelled);
    if (cancelled)
        throw ExportCancelled();
    if (r.status != 0)
        return std::nullopt;
    double tb = 0.0;
    std::istringstream lines(r.out);
    std::string line;
    while (std::getline(lines, line)) {
        if (line.starts_with("#tb 0:"))
            tb = parse_rate(strip(line.substr(6)));
        if (line.empty() || line[0] == '#')
            continue;
        // "stream, dts, pts, duration, size, crc"
        size_t c1 = line.find(','), c2 = line.find(',', c1 + 1),
               c3 = line.find(',', c2 + 1);
        if (c3 == std::string::npos || tb <= 0.0)
            return std::nullopt;
        try {
            return std::stod(line.substr(c2 + 1, c3 - c2 - 1)) * tb;
        } catch (const std::exception &) {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

// The -ss value that makes a stream copy start exactly on the keyframe at
// part.start, or nothing if no candidate does. An input seek only promises
// "a keyframe near here": for containers that don't seek by PTS (Matroska)
// ffmpeg backs the target off by 3/23s when the stream has B-frames, and
// the copy then starts a whole GOP early: right frame count, wrong
// frames. The back-off also differs by release (3/23s in ffmpeg 9, about
// a frame more in 6 and 7). Rather than model ffmpeg's seek rules per
// container and version, try a few targets from the keyframe itself to
// half a second past it and keep the first that provably lands on it. A
// target that overshoots into the next GOP fails the check like any
// other.
std::optional<double> verified_copy_seek(const std::string &source,
                                         const Part &part,
                                         const VideoInfo &info,
                                         const std::atomic<bool> *cancel) {
    const double want = part.start + info.video_start;
    for (double past : {0.0, 3.0 / 23.0 + 0.001, 0.2, 0.3, 0.5}) {
        const double seek = part.start + past;
        std::optional<double> pts = copy_landing(source, seek, cancel);
        if (pts && std::abs(*pts - want) < 0.5 / info.fps)
            return seek;
    }
    return std::nullopt;
}

void render_part(const std::string &source, const Part &planned,
                 const VideoInfo &info, const std::string &ts_path,
                 const std::atomic<bool> *cancel,
                 const std::function<void(int)> &on_frame) {
    Part part = planned;
    if (!part.reencode) {
        if (std::optional<double> seek =
                verified_copy_seek(source, part, info, cancel)) {
            part.start = *seek;
        } else {
            // Correct beats lossless: a body that can't be proven to start
            // on its keyframe is re-encoded like the head and tail.
            std::fprintf(stderr,
                         "trimmer: no exact copy seek to %.3fs; "
                         "re-encoding that part\n",
                         part.start);
            part.reencode = true;
        }
    }
    std::vector<std::string> cmd = {
        paths::binary_path("ffmpeg"), "-v", "error", "-y",
        // Don't bake the display rotation into the pixels: keep re-encoded
        // parts at the source's encoded geometry so they match the copied
        // body. The rotation is re-applied as metadata on the final join.
        "-noautorotate",
        "-ss", fmt_seconds(part.start), "-i", source,
        "-frames:v", std::to_string(part.frames),
    };
    if (part.reencode) {
        std::vector<std::string> enc = encode_args(info);
        cmd.insert(cmd.end(), enc.begin(), enc.end());
    } else {
        cmd.insert(cmd.end(), {"-c", "copy"});
    }
    // The first video stream plus all audio. MPEG-TS intermediates can't
    // take text subtitles, data tracks or cover art, and a re-encoded
    // part has no encoder for them ("Encoder not found"); probe() reports
    // what gets left out so the UI can say so at load.
    cmd.insert(cmd.end(), {"-map", "0:v:0", "-map", "0:a?", "-f", "mpegts",
                           ts_path});
    run_ffmpeg(std::move(cmd), cancel, on_frame);
}

// Join TS parts losslessly into the final container (inferred from ext).
// MPEG-TS can't carry display rotation, so re-apply the source's rotation
// as output metadata here (-display_rotation is an input option in
// ffmpeg).
void concat_ts(const std::vector<std::string> &ts_parts,
               const std::string &out_path, std::optional<int> rotation,
               const std::atomic<bool> *cancel) {
    std::string spec = "concat:";
    for (size_t i = 0; i < ts_parts.size(); i++) {
        if (i)
            spec += '|';
        spec += ts_parts[i];
    }
    std::vector<std::string> cmd = {paths::binary_path("ffmpeg"), "-v",
                                    "error", "-y"};
    if (rotation && *rotation != 0)
        cmd.insert(cmd.end(),
                   {"-display_rotation:v:0", std::to_string(*rotation)});
    cmd.insert(cmd.end(), {"-i", spec, "-c", "copy", out_path});
    // Through run_ffmpeg (not run_checked) so Cancel still terminates the
    // mux step; on huge files even a stream copy takes a while.
    run_ffmpeg(std::move(cmd), cancel, nullptr);
}

std::vector<std::vector<Part>> make_plans(const std::vector<Segment> &segments,
                                          const VideoInfo &info,
                                          const std::vector<double> &kfs) {
    std::vector<std::vector<Part>> plans;
    for (const Segment &s : segments)
        plans.push_back(plan_segment(s.in_frame, s.out_frame, info.fps, kfs));
    return plans;
}

void check_cancel(const std::atomic<bool> *cancel) {
    if (cancel && cancel->load())
        throw ExportCancelled();
}

// Temp name for an in-progress output next to its final path: hidden and
// marked ".part", but keeping the real extension last so ffmpeg still
// infers the output container from it.
std::string part_path_for(const std::string &out_path) {
    fs::path p(out_path);
    return (p.parent_path() /
            ("." + p.stem().string() + ".part" + p.extension().string()))
        .string();
}

// Holds the MPEG-TS intermediates, which add up to about the size of the
// whole output. They go in a hidden dir next to the output: the system
// temp dir is commonly a RAM-backed tmpfs that an hour-long recording
// overflows. Falls back to the system temp dir when the output dir can't
// take it (read-only, or a '|' in its path, which the concat: protocol
// would read as a separator).
struct TempDir {
    fs::path path;
    explicit TempDir(const fs::path &out_dir) {
        if (out_dir.string().find('|') == std::string::npos &&
            try_create(out_dir / ".trimmer-export-XXXXXX"))
            return;
        if (!try_create(fs::temp_directory_path() / "trimmer-export-XXXXXX"))
            throw std::runtime_error("Could not create temp directory");
    }
    bool try_create(const fs::path &tmpl_path) {
        std::string tmpl = tmpl_path.string();
        if (!mkdtemp(tmpl.data()))
            return false;
        path = tmpl;
        return true;
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

// Render a segment's planned parts to TS files. Progress is measured in
// source frames rendered: progress(done, total, label) fires as re-encodes
// advance and after each finished part. Returns the TS paths and updates
// the frames-done count.
std::vector<std::string> render_parts(
    const std::string &source, const std::vector<Part> &parts,
    const VideoInfo &info, const fs::path &tmpdir, const std::string &prefix,
    const std::string &label, int &done, int total, const Progress &progress,
    const std::atomic<bool> *cancel) {
    std::vector<std::string> rendered;
    for (size_t i = 0; i < parts.size(); i++) {
        check_cancel(cancel);
        const Part &part = parts[i];
        std::string path =
            (tmpdir / (prefix + "_" + std::to_string(i) + ".ts")).string();
        auto on_frame = [&progress, &label, done, cap = part.frames,
                         total](int f) {
            if (progress)
                progress(done + std::min(f, cap), total, label);
        };
        render_part(source, part, info, path, cancel, on_frame);
        done += part.frames;
        if (progress)
            progress(done, total, label);
        rendered.push_back(std::move(path));
    }
    return rendered;
}

int total_frames_planned(const std::vector<std::vector<Part>> &plans) {
    int total = 0;
    for (const std::vector<Part> &plan : plans)
        for (const Part &p : plan)
            total += p.frames;
    return total;
}

}  // namespace

VideoInfo probe(const std::string &source,
                const std::atomic<bool> *cancel) {
    std::string out = run_checked(
        {
        paths::binary_path("ffprobe"),
        "-v", "error",
        "-show_entries",
        "stream=codec_type,codec_name,r_frame_rate,avg_frame_rate,nb_frames,"
        "start_time,"
        "bit_rate,pix_fmt,"
        "color_range,color_space,color_primaries,color_transfer:"
        "stream_side_data=rotation:format=duration,format_name",
        "-of", "json",
        source,
        },
        cancel);
    json data = json::parse(out);
    // Named so the vstream/astream pointers below don't dangle.
    json streams = data.value("streams", json::array());
    const json *vstream = nullptr, *astream = nullptr;
    std::map<std::string, int> dropped;  // stream kinds the export omits
    for (const json &s : streams) {
        std::string type = s.value("codec_type", "");
        if (type == "video" && !vstream)
            vstream = &s;
        else if (type == "audio" && !astream)
            astream = &s;
        else if (type != "audio")
            dropped[type.empty() ? "unknown" : type]++;
    }
    if (!vstream)
        throw std::runtime_error("No video stream found in " + source);

    VideoInfo info;
    info.fps = parse_rate(vstream->value("r_frame_rate", "0/0"));
    // parse_rate also copes with a missing or "N/A" duration (0), which
    // the frame-count check in the loader then reports clearly.
    info.duration = parse_rate(
        data.value("format", json::object()).value("duration", "0"));
    std::string nb = vstream->value("nb_frames", "");
    info.total_frames = all_digits(nb) ? std::stoi(nb)
                                       : static_cast<int>(std::lround(
                                             info.duration * info.fps));
    info.vcodec = vstream->value("codec_name", "");
    for (const auto &[type, n] : dropped)
        info.dropped_streams += (info.dropped_streams.empty() ? "" : ", ") +
                                std::to_string(n) + " " + type;
    info.video_start = parse_rate(vstream->value("start_time", "0"));
    info.container =
        data.value("format", json::object()).value("format_name", "");
    if (astream)
        info.acodec = astream->value("codec_name", "");

    // The whole tool maps frames <-> time via a constant fps. If the
    // stream's average rate disagrees with its nominal rate it's
    // variable-frame-rate and that mapping drifts; flag it so the UI can
    // warn up front.
    std::string avg = vstream->value("avg_frame_rate", "");
    if (!avg.empty() && avg != "0/0" && avg != "N/A") {
        double avg_fps = parse_rate(avg);
        // 0.5%: well above NTSC-rounding noise (29.97 vs 30 is ~0.1%),
        // well below the gap real VFR recordings show.
        if (avg_fps > 0 && info.fps > 0)
            info.vfr = std::abs(avg_fps - info.fps) / info.fps > 0.005;
    }

    for (const json &sd :
         vstream->value("side_data_list", json::array())) {
        if (sd.contains("rotation")) {
            double r = sd["rotation"].is_string()
                           ? std::stod(sd["rotation"].get<std::string>())
                           : sd["rotation"].get<double>();
            int rot = static_cast<int>(std::lround(r));
            if (rot != 0)
                info.rotation = rot;
        }
    }

    auto tag = [&](const char *key) -> std::optional<std::string> {
        std::string v = vstream->value(key, "");
        if (v.empty() || v == "unknown")
            return std::nullopt;
        return v;
    };
    info.pix_fmt = tag("pix_fmt");
    info.color_range = tag("color_range");
    info.color_space = tag("color_space");
    info.color_primaries = tag("color_primaries");
    info.color_transfer = tag("color_transfer");

    std::string br = vstream->value("bit_rate", "");
    if (all_digits(br))
        info.bit_rate = std::stoll(br);
    return info;
}

std::vector<double> keyframes(const std::string &source,
                              const std::atomic<bool> *cancel) {
    std::string out = run_checked(
        {
            paths::binary_path("ffprobe"),
            "-v", "error",
            "-select_streams", "v:0",
            "-show_entries", "packet=pts_time,flags",
            "-of", "csv=print_section=0",
            source,
        },
        cancel);
    std::vector<double> times;
    std::optional<double> first_pts;  // earliest video packet = frame 0
    std::istringstream lines(out);
    std::string line;
    while (std::getline(lines, line)) {
        size_t comma = line.find(',');
        if (comma == std::string::npos)
            continue;
        std::string pts_time = line.substr(0, comma);
        std::string flags = line.substr(comma + 1);
        if (pts_time.empty() || pts_time == "N/A")
            continue;
        double t = std::stod(pts_time);
        if (!first_pts || t < *first_pts)
            first_pts = t;
        if (flags.find('K') != std::string::npos)
            times.push_back(t);
    }
    // Frame numbers, mpv positions and ffmpeg's input -ss all count from
    // the start of the file, but packet timestamps are absolute: MPEG-TS
    // recordings start at an arbitrary offset (often ~1.4s). Rebase onto
    // the first video frame, or every copy boundary lands that many
    // frames late and the copied body holds the wrong frames.
    if (first_pts)
        for (double &t : times)
            t -= *first_pts;
    std::sort(times.begin(), times.end());
    return times;
}

std::vector<Part> plan_segment(int in_frame, int out_frame, double fps,
                               const std::vector<double> &kfs) {
    // Keyframe times rounded to frame numbers in the source's frame grid.
    std::set<long> kf_frames;
    for (double k : kfs)
        kf_frames.insert(std::lround(k * fps));
    std::optional<int> body_start, body_end;
    for (long f : kf_frames)
        if (in_frame <= f && f <= out_frame) {
            if (!body_start)
                body_start = static_cast<int>(f);
            body_end = static_cast<int>(f);
        }

    // Need a non-empty copy run to be worth splicing.
    if (!body_start || !body_end || *body_end <= *body_start)
        return {{in_frame / fps, out_frame - in_frame, true}};

    std::vector<Part> parts;
    if (*body_start > in_frame)
        parts.push_back({in_frame / fps, *body_start - in_frame, true});
    parts.push_back({*body_start / fps, *body_end - *body_start, false});
    if (out_frame > *body_end)
        parts.push_back({*body_end / fps, out_frame - *body_end, true});
    return parts;
}

bool seeks_imprecisely(const VideoInfo &info) {
    return info.container == "mpegts" || info.container == "mpeg";
}

void assert_supported(const VideoInfo &info) {
    if (seeks_imprecisely(info))
        throw std::runtime_error(IMPRECISE_SOURCE_ERROR);
    if (!TS_VIDEO.contains(info.vcodec))
        throw std::runtime_error(
            "Export doesn't support video codec '" + info.vcodec +
            "' yet; only h264, hevc, mpeg1video, mpeg2video.");
    if (info.acodec && !TS_AUDIO.contains(*info.acodec))
        throw std::runtime_error("Export doesn't support audio codec '" +
                                 *info.acodec +
                                 "' yet; only aac, ac3, eac3, mp2, mp3.");
}

bool is_open_gop(const std::string &source, const std::string &vcodec,
                 const std::atomic<bool> *cancel) {
    // MPEG-1/2 GOPs are commonly open (closed_gop unset) and this scan
    // only parses h264/hevc headers; assume open, so the export
    // re-encodes those segments whole instead of risking a bad splice.
    if (vcodec == "mpeg1video" || vcodec == "mpeg2video")
        return true;
    if (vcodec != "hevc" && vcodec != "h264")
        return false;
    bool cancelled = false;
    subprocess::RunResult r = subprocess::run_streaming(
        {
            paths::binary_path("ffmpeg"), "-hide_banner", "-loglevel",
            "trace", "-t", "12", "-i", source, "-map", "0:v:0",
            "-c", "copy", "-bsf:v", "trace_headers", "-f", "null", "-",
        },
        nullptr, cancel, &cancelled);
    if (cancelled)
        throw LoadCancelled();
    if (r.status != 0) {
        // Don't guess: silently returning false here would mean "closed
        // GOP", green-lighting a copy-splice that may produce a broken
        // export.
        std::string tail = strip(r.err);
        if (tail.size() > 500)
            tail = tail.substr(tail.size() - 500);
        throw std::runtime_error("Could not inspect GOP structure of " +
                                 source + ":\n" + tail);
    }
    // Open-GOP keyframes (HEVC CRA / H.264 recovery-point) carry leading
    // pictures that reference the previous GOP; copy-splicing from one
    // leaves those references dangling.
    if (vcodec == "hevc")
        return r.err.find("(CRA_NUT)") != std::string::npos ||
               r.err.find("(RASL_N)") != std::string::npos ||
               r.err.find("(RASL_R)") != std::string::npos ||
               r.err.find("(BLA") != std::string::npos;
    // The trace wording changed across ffmpeg releases ("Recovery Point"
    // heading in 9.x); the syntax element name is the stable part. x264
    // only emits the SEI on non-IDR keyframes, so closed-GOP streams have
    // none.
    return r.err.find("recovery_frame_cnt") != std::string::npos ||
           r.err.find("Recovery Point") != std::string::npos ||
           r.err.find("recovery_point") != std::string::npos;
}

std::vector<std::string> separate_output_paths(const std::string &source,
                                               int n_segments,
                                               const std::string &out_dir) {
    fs::path p(source);
    std::string base = p.stem().string();
    std::string ext = p.extension().string();
    std::vector<std::string> out;
    for (int i = 0; i < n_segments; i++) {
        char num[16];
        std::snprintf(num, sizeof num, "_%03d", i + 1);
        out.push_back((fs::path(out_dir) / (base + num + ext)).string());
    }
    return out;
}

std::vector<std::string> export_separate(
    const std::string &source, const std::vector<Segment> &segments,
    const VideoInfo &info, std::vector<double> kfs, const std::string &out_dir,
    const Progress &progress, const std::atomic<bool> *cancel) {
    assert_supported(info);
    if (info.open_gop)
        kfs.clear();  // no clean copy boundaries: re-encode segments whole
    fs::create_directories(out_dir);
    std::vector<std::string> out_paths = separate_output_paths(
        source, static_cast<int>(segments.size()), out_dir);
    std::vector<std::vector<Part>> plans = make_plans(segments, info, kfs);
    int total = total_frames_planned(plans);
    int done = 0;

    TempDir tmp{fs::absolute(out_dir)};
    // Write every segment to a hidden .part name first and rename the
    // whole batch into place only once all of them rendered: a cancelled
    // or failed run then leaves no mix of new and stale outputs behind.
    std::vector<std::string> part_paths;
    size_t renamed = 0;
    try {
        for (size_t i = 0; i < plans.size(); i++) {
            std::string label = "Segment " + std::to_string(i + 1) + " of " +
                                std::to_string(segments.size());
            std::vector<std::string> ts_parts = render_parts(
                source, plans[i], info, tmp.path, "seg" + std::to_string(i),
                label, done, total, progress, cancel);
            check_cancel(cancel);
            if (progress)
                progress(done, total,
                         "Writing segment " + std::to_string(i + 1));
            part_paths.push_back(part_path_for(out_paths[i]));
            concat_ts(ts_parts, part_paths.back(), info.rotation, cancel);
        }
        for (; renamed < part_paths.size(); renamed++)
            fs::rename(part_paths[renamed], out_paths[renamed]);
    } catch (...) {
        // All-or-nothing also holds if a rename in the commit loop threw:
        // roll back the outputs already renamed along with the temps.
        for (size_t i = 0; i < part_paths.size(); i++) {
            std::error_code ec;
            fs::remove(i < renamed ? out_paths[i] : part_paths[i], ec);
        }
        throw;
    }
    return out_paths;
}

std::string export_merged(const std::string &source,
                          const std::vector<Segment> &segments,
                          const VideoInfo &info, std::vector<double> kfs,
                          const std::string &out_path,
                          const Progress &progress,
                          const std::atomic<bool> *cancel) {
    assert_supported(info);
    if (info.open_gop)
        kfs.clear();  // no clean copy boundaries: re-encode segments whole
    std::vector<std::vector<Part>> plans = make_plans(segments, info, kfs);
    int total = total_frames_planned(plans);
    int done = 0;

    TempDir tmp{fs::absolute(out_path).parent_path()};
    std::vector<std::string> all_parts;
    for (size_t i = 0; i < plans.size(); i++) {
        std::string label = "Segment " + std::to_string(i + 1) + " of " +
                            std::to_string(segments.size());
        std::vector<std::string> ts_parts = render_parts(
            source, plans[i], info, tmp.path, "seg" + std::to_string(i),
            label, done, total, progress, cancel);
        all_parts.insert(all_parts.end(), ts_parts.begin(), ts_parts.end());
    }
    check_cancel(cancel);
    if (progress)
        progress(done, total, "Writing merged file");
    // Same .part + rename dance as export_separate: never leave a
    // half-written file under the final name.
    std::string part = part_path_for(out_path);
    try {
        concat_ts(all_parts, part, info.rotation, cancel);
        fs::rename(part, out_path);
    } catch (...) {
        std::error_code ec;
        fs::remove(part, ec);
        throw;
    }
    return out_path;
}

}  // namespace cutter
