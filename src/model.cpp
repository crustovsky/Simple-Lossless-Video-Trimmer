#include "model.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <stdexcept>

#include <nlohmann/json.hpp>

using nlohmann::json;
namespace fs = std::filesystem;

Model::Model(std::string source_, double fps_, int total_frames_)
    : source(std::move(source_)),
      fps(fps_),
      total_frames(total_frames_),
      segments{{0, total_frames_}} {}

// --- undo / redo --------------------------------------------------------

void Model::checkpoint() {
    undo_.push_back(snapshot());
    if (undo_.size() > UNDO_LIMIT)
        undo_.erase(undo_.begin());
    redo_.clear();
}

bool Model::undo() {
    if (undo_.empty())
        return false;
    redo_.push_back(snapshot());
    segments = std::move(undo_.back().segments);
    selected = undo_.back().selected;
    undo_.pop_back();
    dirty = true;
    return true;
}

bool Model::redo() {
    if (redo_.empty())
        return false;
    undo_.push_back(snapshot());
    segments = std::move(redo_.back().segments);
    selected = redo_.back().selected;
    redo_.pop_back();
    dirty = true;
    return true;
}

// --- editing ------------------------------------------------------------

std::optional<int> Model::segment_at(int frame) const {
    for (size_t i = 0; i < segments.size(); i++)
        if (segments[i].in_frame <= frame && frame < segments[i].out_frame)
            return static_cast<int>(i);
    return std::nullopt;
}

std::optional<int> Model::next_kept_frame(int frame) const {
    for (const Segment &seg : segments)
        if (seg.out_frame > frame)
            return std::max(frame, seg.in_frame);
    return std::nullopt;
}

std::optional<int> Model::prev_kept_frame(int frame) const {
    for (auto it = segments.rbegin(); it != segments.rend(); ++it)
        if (it->in_frame <= frame)
            return std::min(frame, it->out_frame - 1);
    return std::nullopt;
}

bool Model::split(int index, int frame) {
    Segment seg = segments[index];
    if (!(seg.in_frame < frame && frame < seg.out_frame))
        return false;
    checkpoint();
    segments[index] = {seg.in_frame, frame};
    segments.insert(segments.begin() + index + 1, {frame, seg.out_frame});
    selected = index;
    dirty = true;
    return true;
}

bool Model::set_in(int index, int frame, bool record) {
    Segment &seg = segments[index];
    int lower = index > 0 ? segments[index - 1].out_frame : 0;
    if (!(lower <= frame && frame < seg.out_frame))
        return false;
    if (record)
        checkpoint();
    seg.in_frame = frame;
    dirty = true;
    return true;
}

bool Model::set_out(int index, int frame, bool record) {
    Segment &seg = segments[index];
    int upper = index + 1 < static_cast<int>(segments.size())
                    ? segments[index + 1].in_frame
                    : total_frames;
    if (!(seg.in_frame < frame && frame <= upper))
        return false;
    if (record)
        checkpoint();
    seg.out_frame = frame;
    dirty = true;
    return true;
}

bool Model::merge(int index) {
    if (segments.size() <= 1)
        return false;
    checkpoint();
    Segment seg = segments[index];
    if (index > 0) {
        segments[index - 1].out_frame = seg.out_frame;
        segments.erase(segments.begin() + index);
        selected = index - 1;
    } else {
        segments[index + 1].in_frame = seg.in_frame;
        segments.erase(segments.begin() + index);
        selected = 0;
    }
    dirty = true;
    return true;
}

bool Model::delete_segment(int index) {
    if (segments.size() <= 1)
        return false;
    checkpoint();
    segments.erase(segments.begin() + index);
    selected = std::min(selected, static_cast<int>(segments.size()) - 1);
    dirty = true;
    return true;
}

// --- sidecar ------------------------------------------------------------

std::string Model::sidecar_path(const std::string &source) {
    return source + ".json";
}

std::string Model::to_json() const {
    // ordered_json keeps the Python app's key order, so the two
    // implementations serialize identically, not just compatibly.
    nlohmann::ordered_json segs = nlohmann::ordered_json::array();
    for (const Segment &s : segments)
        segs.push_back({{"in", s.in_frame}, {"out", s.out_frame}});
    nlohmann::ordered_json j{{"version", SCHEMA_VERSION},
                             {"source", fs::path(source).filename().string()},
                             {"fps", fps},
                             {"segments", segs}};
    return j.dump(2);
}

std::string Model::save() {
    std::string path = sidecar_path(source);
    // Write a temp file and rename it into place: a full disk or a crash
    // mid-write must not truncate the sidecar that holds the last good
    // edits.
    std::string tmp = path + ".tmp";
    std::ofstream f(tmp);
    if (!f)
        throw std::runtime_error("Cannot write sidecar " + path);
    f << to_json();
    f.close();
    std::error_code ec;
    if (f.fail() || (fs::rename(tmp, path, ec), ec)) {
        fs::remove(tmp, ec);
        throw std::runtime_error("Failed writing sidecar " + path);
    }
    dirty = false;
    return path;
}

bool Model::load_sidecar() {
    std::string path = sidecar_path(source);
    if (!fs::is_regular_file(path))
        return false;
    std::ifstream f(path);
    json data;
    try {
        data = json::parse(f);
    } catch (const json::exception &e) {
        throw std::runtime_error("Sidecar " + path + " is not valid JSON: " +
                                 e.what());
    }
    if (!data.contains("version") || data["version"] != SCHEMA_VERSION)
        throw std::runtime_error("Unsupported sidecar version in " + path);
    std::string name = fs::path(source).filename().string();
    if (!data.contains("source") || data["source"] != name)
        throw std::runtime_error("Sidecar " + path + " is for '" +
                                 data.value("source", std::string("?")) +
                                 "', not '" + name + "'.");
    if (!data.contains("segments") || !data["segments"].is_array())
        throw std::runtime_error("Sidecar " + path + " has no segments.");
    std::vector<Segment> segs;
    for (const json &s : data["segments"]) {
        if (!s.contains("in") || !s.contains("out") ||
            !s["in"].is_number_integer() || !s["out"].is_number_integer())
            throw std::runtime_error("Sidecar " + path +
                                     " has non-integer frame numbers.");
        // Range-check before narrowing: get<int> silently truncates a
        // 64-bit value instead of throwing.
        int64_t in_v = s["in"].get<int64_t>();
        int64_t out_v = s["out"].get<int64_t>();
        if (in_v < 0 || out_v < 0 || in_v > INT32_MAX || out_v > INT32_MAX)
            throw std::runtime_error("Sidecar " + path +
                                     " has out-of-range frame numbers.");
        segs.push_back({static_cast<int>(in_v), static_cast<int>(out_v)});
    }
    validate(segs, path);
    segments = std::move(segs);
    selected = 0;
    dirty = false;
    undo_.clear();
    redo_.clear();
    return true;
}

void Model::validate(const std::vector<Segment> &segs,
                     const std::string &path) const {
    if (segs.empty())
        throw std::runtime_error("Sidecar " + path + " has no segments.");
    int prev_out = 0;
    for (const Segment &seg : segs) {
        if (!(prev_out <= seg.in_frame && seg.in_frame < seg.out_frame &&
              seg.out_frame <= total_frames))
            throw std::runtime_error(
                "Sidecar " + path + " has segment [" +
                std::to_string(seg.in_frame) + ", " +
                std::to_string(seg.out_frame) + ") outside the source's " +
                std::to_string(total_frames) +
                " frames or out of order; stale sidecar from a different "
                "recording?");
        prev_out = seg.out_frame;
    }
}
