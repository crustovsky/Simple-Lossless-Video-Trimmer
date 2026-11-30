// Smart-render planning: parts must cover exactly the kept frame range.
// Mirrors tests/test_cutter.py in the Python reference implementation.

#include <cmath>
#include <initializer_list>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include "cutter.h"

using cutter::Part;
using cutter::plan_segment;
using cutter::separate_output_paths;

namespace {

constexpr double FPS = 30.0;

std::vector<double> kf_seconds(std::initializer_list<int> frames,
                               double fps = FPS) {
    std::vector<double> out;
    for (int f : frames)
        out.push_back(f / fps);
    return out;
}

// Parts must tile [in, out) exactly: contiguous starts, frames sum up.
void check_covers(const std::vector<Part> &parts, int in_frame,
                  int out_frame) {
    int sum = 0;
    for (const Part &p : parts)
        sum += p.frames;
    CHECK(sum == out_frame - in_frame);
    int expect = in_frame;
    for (const Part &p : parts) {
        CHECK(std::lround(p.start * FPS) == expect);
        CHECK(p.frames > 0);
        expect += p.frames;
    }
}

std::vector<bool> reencodes(const std::vector<Part> &parts) {
    std::vector<bool> out;
    for (const Part &p : parts)
        out.push_back(p.reencode);
    return out;
}

}  // namespace

TEST_CASE("head, copy, tail") {
    auto kfs = kf_seconds({0, 150, 200, 300});
    auto parts = plan_segment(100, 250, FPS, kfs);
    check_covers(parts, 100, 250);
    CHECK(reencodes(parts) == std::vector<bool>{true, false, true});
    const Part &body = parts[1];
    CHECK(std::lround(body.start * FPS) == 150);  // copy starts on a keyframe
    CHECK(body.frames == 50);  // ...and ends on one (150..200)
}

TEST_CASE("boundaries on keyframes copy everything") {
    auto parts = plan_segment(90, 210, FPS, kf_seconds({0, 90, 150, 210, 300}));
    check_covers(parts, 90, 210);
    CHECK(reencodes(parts) == std::vector<bool>{false});
}

TEST_CASE("no interior keyframe re-encodes whole") {
    auto parts = plan_segment(100, 140, FPS, kf_seconds({0, 300}));
    check_covers(parts, 100, 140);
    CHECK(reencodes(parts) == std::vector<bool>{true});
}

TEST_CASE("single interior keyframe re-encodes whole") {
    // One keyframe inside gives an empty copy run: not worth splicing.
    auto parts = plan_segment(100, 250, FPS, kf_seconds({0, 150, 300}));
    check_covers(parts, 100, 250);
    CHECK(reencodes(parts) == std::vector<bool>{true});
}

TEST_CASE("no keyframes at all") {
    auto parts = plan_segment(0, 900, FPS, {});
    check_covers(parts, 0, 900);
    CHECK(reencodes(parts) == std::vector<bool>{true});
}

TEST_CASE("in point on keyframe needs no head") {
    auto parts = plan_segment(150, 250, FPS, kf_seconds({0, 150, 200, 300}));
    check_covers(parts, 150, 250);
    CHECK(reencodes(parts) == std::vector<bool>{false, true});
}

TEST_CASE("out point on keyframe needs no tail") {
    auto parts = plan_segment(100, 200, FPS, kf_seconds({0, 150, 200, 300}));
    check_covers(parts, 100, 200);
    CHECK(reencodes(parts) == std::vector<bool>{true, false});
}

TEST_CASE("full coverage survives NTSC rates") {
    double fps = GENERATE(30.0, 29.97002997002997, 59.94005994005994);
    auto kfs = kf_seconds({0, 60, 120, 180, 240}, fps);
    auto parts = plan_segment(45, 230, fps, kfs);
    int sum = 0;
    for (const Part &p : parts)
        sum += p.frames;
    CHECK(sum == 230 - 45);
}

TEST_CASE("separate output paths naming") {
    auto paths = separate_output_paths("/videos/rec.MOV", 2, "/tmp/out");
    CHECK(paths == std::vector<std::string>{"/tmp/out/rec_001.MOV",
                                            "/tmp/out/rec_002.MOV"});
}

TEST_CASE("assert_supported refuses MPEG-TS/PS sources") {
    cutter::VideoInfo info;
    info.vcodec = "h264";
    for (const char *container : {"mpegts", "mpeg"}) {
        info.container = container;
        CHECK_THROWS_WITH(cutter::assert_supported(info),
                          Catch::Matchers::ContainsSubstring("Remux first"));
    }
    info.container = "matroska,webm";
    CHECK_NOTHROW(cutter::assert_supported(info));
}

TEST_CASE("assert_supported gates on TS-carriable codecs") {
    cutter::VideoInfo info;
    info.vcodec = "h264";
    info.acodec = "aac";
    CHECK_NOTHROW(cutter::assert_supported(info));

    info.vcodec = "mpeg2video";
    CHECK_NOTHROW(cutter::assert_supported(info));

    info.vcodec = "vp9";  // fine to preview, but TS can't carry it
    CHECK_THROWS_WITH(cutter::assert_supported(info),
                      Catch::Matchers::ContainsSubstring("vp9"));

    info.vcodec = "h264";
    info.acodec = "opus";
    CHECK_THROWS_WITH(cutter::assert_supported(info),
                      Catch::Matchers::ContainsSubstring("opus"));

    info.acodec = std::nullopt;  // video-only sources are fine
    CHECK_NOTHROW(cutter::assert_supported(info));
}
