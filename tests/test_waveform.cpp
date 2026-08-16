// Waveform peak cache: round-trip, staleness, and (if ffmpeg) extraction.
// Mirrors tests/test_waveform.py in the Python reference implementation.

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "paths.h"
#include "subprocess.h"
#include "waveform.h"

namespace fs = std::filesystem;
using waveform::Peaks;

namespace {

struct TmpDir {
    fs::path path;
    TmpDir() {
        std::string tmpl =
            (fs::temp_directory_path() / "trimmer-test-XXXXXX").string();
        if (!mkdtemp(tmpl.data()))
            throw std::runtime_error("mkdtemp failed");
        path = tmpl;
    }
    ~TmpDir() { fs::remove_all(path); }
};

std::string fake_source(const TmpDir &tmp,
                        const std::string &data = "not really video") {
    fs::path src = tmp.path / "rec.mp4";
    std::ofstream(src, std::ios::binary) << data;
    return src.string();
}

Peaks some_peaks() { return Peaks{50, {-10, -20, -5}, {12, 25, 7}}; }

bool have_ffmpeg() {
    try {
        paths::binary_path("ffmpeg");
        return true;
    } catch (const std::runtime_error &) {
        return false;
    }
}

}  // namespace

TEST_CASE("peaks cache round trip") {
    TmpDir tmp;
    std::string src = fake_source(tmp);
    waveform::save(src, some_peaks());
    auto loaded = waveform::load(src);
    REQUIRE(loaded.has_value());
    CHECK(loaded->pps == 50);
    CHECK(loaded->mins == std::vector<int8_t>{-10, -20, -5});
    CHECK(loaded->maxs == std::vector<int8_t>{12, 25, 7});
}

TEST_CASE("missing cache is nullopt") {
    TmpDir tmp;
    CHECK(!waveform::load(fake_source(tmp)).has_value());
}

TEST_CASE("stale cache when source changes") {
    TmpDir tmp;
    std::string src = fake_source(tmp);
    waveform::save(src, some_peaks());
    // source replaced/appended -> size changes
    std::ofstream(src, std::ios::binary | std::ios::app) << "more";
    CHECK(!waveform::load(src).has_value());
}

TEST_CASE("stale cache when mtime changes") {
    TmpDir tmp;
    std::string src = fake_source(tmp);
    waveform::save(src, some_peaks());
    fs::last_write_time(src, fs::last_write_time(src) +
                                 std::chrono::nanoseconds(1000000));
    CHECK(!waveform::load(src).has_value());
}

TEST_CASE("corrupt cache is nullopt") {
    TmpDir tmp;
    std::string src = fake_source(tmp);
    std::ofstream(waveform::peaks_path(src), std::ios::binary) << "garbage";
    CHECK(!waveform::load(src).has_value());
}

TEST_CASE("truncated cache is nullopt") {
    TmpDir tmp;
    std::string src = fake_source(tmp);
    waveform::save(src, some_peaks());
    std::string path = waveform::peaks_path(src);
    fs::resize_file(path, fs::file_size(path) - 2);
    CHECK(!waveform::load(src).has_value());
}

TEST_CASE("extract sine") {
    if (!have_ffmpeg())
        SKIP("needs ffmpeg");
    TmpDir tmp;
    std::string src = (tmp.path / "tone.wav").string();
    auto r = subprocess::run({paths::binary_path("ffmpeg"), "-v", "error",
                              "-y", "-f", "lavfi", "-i",
                              "sine=frequency=200:duration=2", src});
    REQUIRE(r.status == 0);
    Peaks peaks = waveform::extract(src);
    // 2 s of audio -> ~2 * pps buckets; ffmpeg's sine defaults to amplitude
    // 0.125 of full scale, i.e. ~16 in int8 peaks, symmetric around zero.
    CHECK(std::abs(static_cast<int>(peaks.mins.size()) - 2 * peaks.pps) <= 1);
    int hi = *std::max_element(peaks.maxs.begin(), peaks.maxs.end());
    int lo = *std::min_element(peaks.mins.begin(), peaks.mins.end());
    CHECK((12 <= hi && hi <= 20));
    CHECK((-20 <= lo && lo <= -12));
    CHECK(std::abs(hi + lo) <= 2);  // roughly symmetric
}

TEST_CASE("extract with no audio fails loudly") {
    if (!have_ffmpeg())
        SKIP("needs ffmpeg");
    TmpDir tmp;
    std::string src = (tmp.path / "silent.mp4").string();
    auto r = subprocess::run({paths::binary_path("ffmpeg"), "-v", "error",
                              "-y", "-f", "lavfi", "-i",
                              "testsrc2=duration=1:size=64x64:rate=10", src});
    REQUIRE(r.status == 0);
    CHECK_THROWS_AS(waveform::extract(src), std::runtime_error);
}
