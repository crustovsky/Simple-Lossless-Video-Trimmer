// Edit-state invariants: split/merge/set_in/set_out/delete and the sidecar.
// Mirrors tests/test_model.py in the Python reference implementation.

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "model.h"

namespace fs = std::filesystem;

namespace {

Model make(int total = 900) { return Model("rec.mp4", 30.0, total); }

std::vector<std::pair<int, int>> spans(const Model &m) {
    std::vector<std::pair<int, int>> out;
    for (const Segment &s : m.segments)
        out.emplace_back(s.in_frame, s.out_frame);
    return out;
}

using Spans = std::vector<std::pair<int, int>>;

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

Model model_for(const TmpDir &tmp, int total = 900) {
    fs::path src = tmp.path / "rec.mp4";
    std::ofstream(src).flush();  // touch
    return Model(src.string(), 30.0, total);
}

}  // namespace

TEST_CASE("starts as one full segment") {
    Model m = make();
    CHECK(spans(m) == Spans{{0, 900}});
    CHECK(m.selected == 0);
    CHECK(!m.dirty);
}

TEST_CASE("split keeps timeline contiguous") {
    Model m = make();
    CHECK(m.split(0, 300));
    CHECK(spans(m) == Spans{{0, 300}, {300, 900}});
    CHECK(m.dirty);
}

TEST_CASE("split rejects boundaries") {
    Model m = make();
    m.split(0, 300);
    CHECK(!m.split(0, 0));    // in point
    CHECK(!m.split(0, 300));  // out point == existing boundary
    CHECK(spans(m) == Spans{{0, 300}, {300, 900}});
}

TEST_CASE("set_in/set_out within bounds only") {
    Model m = make();
    m.split(0, 300);
    CHECK(m.set_in(1, 350));   // opens a gap 300..350
    CHECK(m.set_out(0, 250));  // opens a gap 250..300
    CHECK(spans(m) == Spans{{0, 250}, {350, 900}});
    // rejected, not clamped
    CHECK(!m.set_in(1, 200));  // before previous out
    CHECK(!m.set_in(1, 900));  // not strictly before own out
    CHECK(!m.set_out(0, 400)); // past next segment's in
    CHECK(!m.set_out(0, 0));   // not strictly after own in
    CHECK(spans(m) == Spans{{0, 250}, {350, 900}});
}

TEST_CASE("set_in may reclaim gap up to previous out") {
    Model m = make();
    m.split(0, 300);
    m.set_in(1, 350);
    CHECK(m.set_in(1, 300));  // gap reclaimed exactly to the neighbour's out
    CHECK(spans(m) == Spans{{0, 300}, {300, 900}});
}

TEST_CASE("merge absorbs range and gap") {
    Model m = make();
    m.split(0, 300);
    m.set_in(1, 350);
    CHECK(m.merge(1));  // dissolves into the left neighbour, reclaims the gap
    CHECK(spans(m) == Spans{{0, 900}});
    CHECK(m.selected == 0);
}

TEST_CASE("merge first segment goes right") {
    Model m = make();
    m.split(0, 300);
    CHECK(m.merge(0));
    CHECK(spans(m) == Spans{{0, 900}});
}

TEST_CASE("merge single segment refused") {
    Model m = make();
    CHECK(!m.merge(0));
}

TEST_CASE("delete leaves gap") {
    Model m = make();
    m.split(0, 300);
    CHECK(m.delete_segment(0));
    CHECK(spans(m) == Spans{{300, 900}});
}

TEST_CASE("delete last segment refused") {
    Model m = make();
    CHECK(!m.delete_segment(0));
}

TEST_CASE("segment_at") {
    Model m = make();
    m.split(0, 300);
    m.set_in(1, 350);
    CHECK(m.segment_at(0) == 0);
    CHECK(m.segment_at(299) == 0);
    CHECK(!m.segment_at(320).has_value());  // in the gap
    CHECK(m.segment_at(350) == 1);
    CHECK(m.segment_at(899) == 1);
    CHECK(!m.segment_at(900).has_value());
}

// --- sidecar ------------------------------------------------------------

TEST_CASE("sidecar save goes through a temp file") {
    TmpDir tmp;
    Model m = model_for(tmp);
    m.split(0, 300);
    m.save();
    fs::path sidecar = tmp.path / "rec.mp4.json";
    CHECK(fs::exists(sidecar));
    CHECK(!fs::exists(tmp.path / "rec.mp4.json.tmp"));

    // A save that can't write must leave the last good sidecar alone
    // (blocked here by a directory squatting on the temp name).
    fs::create_directory(tmp.path / "rec.mp4.json.tmp");
    m.split(1, 600);
    CHECK_THROWS(m.save());
    CHECK(m.dirty);
    Model m2 = model_for(tmp);
    CHECK(m2.load_sidecar());
    CHECK(spans(m2) == Spans{{0, 300}, {300, 900}});
}

TEST_CASE("sidecar round trip") {
    TmpDir tmp;
    Model m = model_for(tmp);
    m.split(0, 300);
    m.set_in(1, 350);
    m.save();
    CHECK(!m.dirty);

    Model m2 = model_for(tmp);
    CHECK(m2.load_sidecar());
    CHECK(spans(m2) == Spans{{0, 300}, {350, 900}});
    CHECK(!m2.dirty);
}

TEST_CASE("no sidecar is not an error") {
    TmpDir tmp;
    CHECK(!model_for(tmp).load_sidecar());
}

TEST_CASE("sidecar rejects inconsistent data") {
    auto data = GENERATE(as<std::string>{},
        // version
        R"({"version": 2, "source": "rec.mp4", "segments": [{"in": 0, "out": 10}]})",
        // wrong-source
        R"({"version": 1, "source": "other.mp4", "segments": [{"in": 0, "out": 10}]})",
        // empty
        R"({"version": 1, "source": "rec.mp4", "segments": []})",
        // past-end
        R"({"version": 1, "source": "rec.mp4", "segments": [{"in": 0, "out": 2000}]})",
        // inverted
        R"({"version": 1, "source": "rec.mp4", "segments": [{"in": 200, "out": 100}]})",
        // overlap
        R"({"version": 1, "source": "rec.mp4", "segments": [{"in": 0, "out": 500}, {"in": 400, "out": 600}]})",
        // non-integer
        R"({"version": 1, "source": "rec.mp4", "segments": [{"in": 0.5, "out": 10}]})");
    TmpDir tmp;
    Model m = model_for(tmp);
    std::ofstream(tmp.path / "rec.mp4.json") << data;
    CHECK_THROWS_AS(m.load_sidecar(), std::runtime_error);
    // the model keeps its pristine full-length timeline
    CHECK(spans(m) == Spans{{0, 900}});
}

TEST_CASE("segment length") { CHECK(Segment{10, 25}.length() == 15); }

// --- undo / redo --------------------------------------------------------

TEST_CASE("undo/redo round trip") {
    Model m = make();
    m.split(0, 300);
    m.delete_segment(0);
    CHECK(spans(m) == Spans{{300, 900}});
    CHECK(m.undo());
    CHECK(spans(m) == Spans{{0, 300}, {300, 900}});
    CHECK(m.undo());
    CHECK(spans(m) == Spans{{0, 900}});
    CHECK(!m.undo());  // stack exhausted
    CHECK(m.redo());
    CHECK(spans(m) == Spans{{0, 300}, {300, 900}});
    CHECK(m.redo());
    CHECK(spans(m) == Spans{{300, 900}});
    CHECK(!m.redo());
}

TEST_CASE("undo restores selection") {
    Model m = make();
    m.split(0, 300);
    m.selected = 1;
    m.delete_segment(1);
    m.undo();
    CHECK(m.selected == 1);
}

TEST_CASE("new edit clears redo") {
    Model m = make();
    m.split(0, 300);
    m.undo();
    m.split(0, 500);
    CHECK(!m.redo());
    CHECK(spans(m) == Spans{{0, 500}, {500, 900}});
}

TEST_CASE("rejected edits record nothing") {
    Model m = make();
    CHECK(!m.split(0, 0));
    CHECK(!m.set_in(0, 900));
    CHECK(!m.delete_segment(0));
    CHECK(!m.undo());
}

TEST_CASE("unrecorded moves fold into checkpoint") {
    // An edge drag: one checkpoint, then many record=false moves.
    Model m = make();
    m.split(0, 300);
    m.checkpoint();
    for (int f : {310, 320, 330})
        CHECK(m.set_in(1, f, false));
    CHECK(m.undo());  // the whole drag undoes as one step
    CHECK(spans(m) == Spans{{0, 300}, {300, 900}});
}

TEST_CASE("undo marks dirty") {
    Model m = make();
    m.split(0, 300);
    m.dirty = false;
    m.undo();
    CHECK(m.dirty);
}

TEST_CASE("sidecar load clears history") {
    TmpDir tmp;
    Model m = model_for(tmp);
    m.split(0, 300);
    m.save();
    Model m2 = model_for(tmp);
    m2.split(0, 100);
    m2.load_sidecar();
    CHECK(!m2.undo());
    CHECK(!m2.redo());
}

TEST_CASE("next/prev kept frame") {
    Model m = make();
    m.split(0, 300);
    m.set_out(0, 250);  // gap 250..300
    m.set_in(1, 350);   // gap 300..350 (contiguous: 250..350 discarded)
    // kept frames pass through unchanged
    CHECK(m.next_kept_frame(100) == 100);
    CHECK(m.prev_kept_frame(100) == 100);
    // inside the gap: forward lands on the next in point, backward on out-1
    CHECK(m.next_kept_frame(280) == 350);
    CHECK(m.prev_kept_frame(280) == 249);
    // past the last segment / before the first
    CHECK(!m.next_kept_frame(900).has_value());
    CHECK(m.prev_kept_frame(899) == 899);
    m.set_in(0, 50);  // gap 0..50
    CHECK(!m.prev_kept_frame(20).has_value());
    CHECK(m.next_kept_frame(0) == 50);
}
