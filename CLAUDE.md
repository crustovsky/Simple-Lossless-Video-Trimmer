# CLAUDE.md

## What this is

A C++ / Dear ImGui rewrite of the Python / PySide6 original, archived as
[Simple-Lossless-Video-Trimmer-python](https://github.com/crustovsky/Simple-Lossless-Video-Trimmer-python)
(a local checkout is expected as the sibling dir
`../Simple-Lossless-Video-Trimmer`). One job: load a long recording, cut
it on a single-track timeline, export the result losslessly where
possible.

This is **not** a video editor. No multi-track, no transitions, no
compositing, no effects, no titles. If a feature request drifts toward
"a small Kdenlive", it's out of scope. Do one thing well.

**Why the rewrite:** packaging. The Python app works (v0.1.0 released as a
Linux AppImage) but ships a ~350 MB onedir / ~130 MB AppImage, dominated by
the CPython+PySide6 tax and PyInstaller quirks. Target here: a single
~5-10 MB binary, dynamically linked against system ffmpeg/libmpv on Linux
(AUR package at near-zero size; static tarball as fallback). Linux-only:
the Windows port was dropped (no machine to test on); a head start for
any future contributor is parked on the `windows-port` branch.

**The Python repo is the executable spec.** It stays frozen as the
reference implementation; diff behavior against it. Done with v0.2.0:
this repo took over the GitHub name Simple-Lossless-Video-Trimmer (the
local checkout dir is still `trimmer-imgui`); the Python repo lives on
archived as Simple-Lossless-Video-Trimmer-python.

## Compatibility contract (do not break)

- **Sidecar format is byte-compatible** with the Python app: plain JSON next
  to the source (`recording.mp4` -> `recording.mp4.json`), `version: 1`,
  `source` relative, `in`/`out` in frame numbers. A project file written by
  either tool must open in the other.
- **`.peaks` waveform cache format carried over**: binary min/max int8 mono
  envelope at 50 buckets/s, keyed to source size+mtime, fails soft
  (stale/corrupt caches regenerate silently).

## Core workflow (unchanged from the Python app)

1. Load a recording; the timeline starts as one continuous segment.
2. Razor cuts at the playhead **only split**; nothing is discarded by a cut.
3. Trim a segment by shifting its in/out points, **frame-accurate**, never
   keyframe-snapped. Trimmed-off frames become a gap (the discarded region).
4. Keep/discard is **derived, never toggled manually**.
5. Export: **separate files** (one per segment) or **merged** (concatenated).

Keyboard-led, standard NLE conventions: Space play/pause, J/K/L shuttle,
arrows frame-step, Shift+arrows 1s, I/O set in/out on the selected segment
(rejected, not clamped, outside valid range), S razor at playhead, Home/End,
+/- and scroll zoom, \ zoom to fit, Del/Shift+Del delete/cancel segment,
Ctrl+Z/Ctrl+Shift+Z undo/redo, G skip-gaps preview, Ctrl+O/S/E open/save/
export, F1 shortcut reference. Segment edges draggable (6px hit zone,
clamp on drag, coalesced undo step, playhead parks on the trimmed
boundary).

## Stack

- **C++20**, CMake + Ninja.
- **Dear ImGui** (docking not needed; single fixed layout), fetched via
  CMake FetchContent, pinned to a release tag.
- **GLFW** + OpenGL 3.3 core for the window/context.
- **libmpv render API** (`mpv/render_gl.h`): mpv renders into an FBO, shown
  as an image in the layout. Same integration the Python app proved in
  `player.py` (vo=libmpv, render context, update callback marshalled to the
  main loop; free the render context before destroying the mpv handle).
- **ffmpeg/ffprobe via subprocess** (fork/exec + pipes). No ffmpeg
  linking, no wrapper libraries.
- **nativefiledialog-extended** for open/save dialogs (portal-backed on
  Linux).
- JSON: a single-header library (nlohmann/json via FetchContent) is
  acceptable; the sidecar is trivial but hand-rolled JSON is not worth it.
- Tests: **Catch2** (FetchContent). Port `tests/test_model.py` and
  `tests/test_cutter.py`; they guard the frame-exactness the export depends
  on. UI and ffmpeg invocation stay manually tested.

No other dependencies without a clear case.

## Architecture / port map

Keep it flat, mirroring the Python modules:

- `src/main.cpp`: window, GL context, main loop, layout, shortcuts
  (from `main.py`).
- `src/model.{h,cpp}`: edit state, segment ops (split/merge/delete,
  set_in/set_out with reject semantics), undo/redo checkpoints, sidecar
  load/save (from `model.py`; port first, with its tests).
- `src/cutter.{h,cpp}`: probe, keyframe scan, GOP scan, segment planning,
  ffmpeg invocation, TS concat (from `cutter.py`; port against its tests,
  preserving every finding below).
- `src/player.{h,cpp}`: mpv handle + render context wrapper (from
  `player.py`).
- `src/timeline.{h,cpp}`: ImDrawList timeline: segments, gap shading,
  keyframe ticks, ruler, waveform, playhead, zoom/scrub/drag/select (from
  `timeline.py`; immediate mode removes the repaint-cache machinery).
- `src/waveform.{h,cpp}`: peak extraction thread + `.peaks` cache (from
  `waveform.py`).
- `src/paths.{h,cpp}`: single binary resolver: `TRIMMER_FFMPEG` /
  `TRIMMER_FFPROBE` env override -> next to the executable -> PATH (from
  `paths.py`; no PyInstaller/_MEIPASS or ensure_libmpv equivalents needed).

Loading is asynchronous (probe + keyframe scan + GOP scan on a worker
thread behind a cancellable modal): the keyframe scan reads every packet
and would freeze the UI for seconds on hour-long recordings. Export likewise
runs on a worker thread with a cancellable progress modal; parse
`-progress pipe:1` and kill the ffmpeg child on cancel (one open-GOP
whole-segment re-encode can be minutes long).

## Export pipeline findings (hard-won in the Python app; preserve all)

Per kept segment: re-encode head (in-point -> first interior keyframe),
stream-copy body (keyframe -> keyframe), re-encode tail (last interior
keyframe -> out-point); whole-segment re-encode when no keyframe lies
inside.

1. **Frame-exact cuts need `-frames:v N`, not durations.** `-t`/`-to`
   overshoot under B-frame reordering. Every part is bounded by an exact
   frame count, with an input `-ss` seek.
2. **Join via MPEG-TS intermediates + the `concat:` protocol**, not the
   concat demuxer (which produced duplicate/non-monotonic DTS at
   copy<->re-encode joins). ffmpeg auto-inserts `h264_mp4toannexb` /
   `aac_adtstoasc`.
3. **Preserve colour + pixel format on re-encode**: pass `-pix_fmt` and
   `-color_primaries/-trc/-colorspace/-range` from probe, or 10-bit HDR
   heads/tails drop to 8-bit SDR and clash with the copied body.
4. **Rotation**: `-noautorotate` on re-encode (keep encoded geometry),
   re-apply via `-display_rotation` (input option) on the final mux;
   MPEG-TS strips the rotate tag and ffmpeg 8 ignores it anyway.
5. **Open-GOP HEVC can't be copy-spliced** (CRA keyframes with RASL leaders
   dangle after a splice). Detect by sampling ~12s of NAL headers once at
   load; open-GOP sources re-encode each kept segment whole (each then
   starts on a clean IDR and concats fine).
6. **CFR is assumed everywhere** (frame <-> time is `frame / fps`). Probe
   flags VFR (avg vs nominal rate differing >0.5%) and the UI warns on
   load suggesting a CFR remux. Timestamp-based positions are deliberately
   not attempted.
7. **A copy seek is verified before it is used.** An input `-ss` only
   promises "a keyframe near here". For containers that don't seek by
   PTS (Matroska, so every OBS recording) ffmpeg backs the target off
   by 3/23s when the stream has B-frames, and a stream copy then starts
   a whole GOP early: right frame count, wrong frames. Each copy part
   first sends one packet through `-copyts -f framecrc` and reads back
   where it landed; a few targets from the keyframe to half a second
   past it are tried (the back-off is 3/23s in ffmpeg 9, about a frame
   more in 6 and 7), and a body with no provably exact seek is
   re-encoded instead (`verified_copy_seek`). Never model ffmpeg's seek
   rules by container or version.
8. **MPEG-TS and MPEG-PS sources are refused** (`seeks_imprecisely`,
   message suggests a remux to mkv, also shown at load). They have no
   seek index, so re-encoded parts start on the next keyframe and
   copied ones wherever the byte guess lands; nothing short of decoding
   from the start is exact. The same streams in mkv/mp4 cut fine.
9. **Keyframe times are rebased onto the first video frame** (packet
   timestamps are absolute; frame numbers, mpv and `-ss` count from the
   file start). Zero for mp4/mkv, which is why it went unnoticed.
10. **The H.264 open-GOP check greps for `recovery_frame_cnt`**, the
    syntax element name, not the section heading: ffmpeg 9 renamed the
    heading in `trace_headers` output ("Recovery Point") and the old
    `recovery_point` match silently classified every open-GOP H.264
    source as closed.
11. **Parts map the first video stream and the audio only**
    (`-map 0:v:0 -map 0:a?`). Subtitle, data and cover-art streams
    can't go through the TS intermediates (a re-encoded part dies with
    "Encoder not found"); `VideoInfo::dropped_streams` names what is
    left out and the UI says so at load.

**Verify content, not counts.** Findings 7 to 10 all shipped while
exports had exactly the right number of frames. `ctest` runs
`export_e2e` (`tests/e2e.sh` + `tests/e2e_export.cpp`): generated clips
per codec/container, every stream-copied frame compared by `-f
framemd5` hash with the source frame it must be, every frame
(re-encoded ones too) matched by picture against its neighbourhood in
the source. Add a clip there for any new source type before trusting
it. Decode test clips with `-fps_mode passthrough`, or ffmpeg's frame
duplication fakes offsets.

Re-encode params: source codec family (libx264/libx265/...), matched
pix_fmt + colour tags, CRF 18 VBV-capped at 1.5x source video bitrate when
ffprobe reports one. Codec scope is TS-carriable only: video
h264/hevc/mpeg1-2, audio aac/ac3/eac3/mp3/mp2; anything else fails loudly.
MPEG-1/2 video re-encodes via the native mpeg1video/mpeg2video encoders
(-q:v 2) and is conservatively treated as open-GOP, so its segments
re-encode whole (the header scan in finding 5 only parses h264/hevc; the
Python app would copy-splice them and risk a silent bad splice). That
covers MPEG-2 in mkv/mp4; in its usual .mpg/.ts containers the source is
refused (finding 8).

**Verifying exports:** check with `ffmpeg -v error -i FILE -f null -` and/or
`mpv --vo=gpu-next FILE`; the `dmabuf-wayland` VO refuses valid 10-bit HDR
output (playback-env quirk, not a bad export).

## Conventions

- Simplicity and readability over cleverness. Keep it flat; no premature
  abstraction, no speculative config.
- Functions short and named for what they do. Fail loudly with clear
  messages (especially ffmpeg errors and missing keyframes).
- ImGui idiom: state lives in plain structs, drawn every frame; resist
  caching until a profiler says otherwise (the Python app's paint caches
  existed for Qt's repaint model, which does not apply here).
- GPL-3.0-or-later (matches the original; bundling GPL ffmpeg/libmpv
  builds is a non-issue).

## Status

**Spike implemented and smoke-tested** (2026-08-16; the spike existed to
de-risk the mpv-in-ImGui embedding and Hyprland fractional scaling
before any porting, with the Python app as the fallback if it fought
back). `src/main.cpp` was the whole spike: GLFW window + ImGui 1.92 (FontScaleDpi for fractional
scaling), mpv render API into an FBO shown via `ImGui::Image` (redrawn
only on mpv's update callback or FBO resize), letterboxed video area, and
a timeline strip with adaptive ruler ticks, scroll-zoom centred on the
cursor, click/drag-to-seek, and a playhead. Space play/pause, arrows
frame-step. GL loading via libepoxy. Two findings from the first
interactive test: `vo=libmpv` must be set explicitly (otherwise mpv picks
its own VO and opens its own window next to ours), and scrubbing must use
keyframe seeks while dragging with one exact seek on release; a global
`hr-seek=yes` makes every scrub seek decode from the previous keyframe
and can't be realtime. The playhead draws at the drag target during a
scrub so the UI tracks the mouse even when the video lags.

`--smoke` runs ~180 frames unpaused and prints what mpv reported; verified
against a generated 30s H.264/AAC clip (video detected, playback advanced
in real time, clean shutdown). Scrub feel, zoom feel, and fractional
scaling were validated interactively later (2026-08-21 and the v0.2.0
hand-test pass).

**All UI-free logic is ported and under test** (`trimmer_core` static lib;
`ctest` or `./build/trimmer_tests`, every Python test case mirrored in
Catch2):

- `model.{h,cpp}`: segment ops, undo/redo, sidecar. Verified cross-loading
  with the Python app in both directions, and byte-identical serialization
  (`nlohmann::ordered_json` keeps the Python key order).
- `paths.{h,cpp}`: binary resolver (env override -> next-to-exe -> PATH).
- `subprocess.{h,cpp}`: POSIX fork/exec runner; streamed stdout lines
  (ffmpeg `-progress`), SIGTERM-on-cancel, and a raw-chunk sink mode for
  binary output (PCM). (A CreateProcess engine for a would-be Windows
  port sits on the parked `windows-port` branch.)
- `cutter.{h,cpp}`: probe, keyframe scan, plan_segment, open-GOP scan,
  TS-splice export with all six findings preserved. Verified end to end
  against a generated 900-frame H.264/AAC clip: merged + separate exports
  of [100,250)+[400,700) gave exactly 450/150/300 frames, clean decodes.
  (The e2e run caught a dangling pointer into a json temporary in probe();
  fixed.)
- `waveform.{h,cpp}`: peak extraction + `.peaks` cache. Cross-loading with
  the Python app verified in both directions.

**The real timeline is in** (`src/timeline.{h,cpp}`): a timecode ruler
strip that scrubs (exact seek on press, keyframe seeks while dragging,
exact re-land on release) above a clip bar with kept segments over gap
background, click-to-select, edge-drag trimming (6px hit zone with
own-side preference at shared boundaries, 3px drag threshold before any
trim, lazy undo checkpoint on first change, park seeks gated on mpv
being idle with a guaranteed final seek on release), keyframe ticks, a
waveform envelope (min/max cached per pixel column against the view),
and a playhead that holds the seek target until mpv lands (wall-clock
idle backstop so a superseded seek can't pin it). Clicking the clip
bar selects the segment under the cursor and jumps the playhead there
(matching the Python timeline); an edge click only grabs the edge.
Peak extraction runs on a background thread and is
cancellable (quitting kills the ffmpeg child via a flag plumbed through
`run_sink`).

**The keyboard set + model wiring is in** (`main.cpp`): Space, J/K/L
shuttle (ramp 1x->2x->4x->8x, K/Space reset to normal forward),
arrows/Shift+arrows, Home/End, I/O (reject with a status message),
S razor at the playhead's segment, Del/Shift+Del, Ctrl+Z/Shift+Z/Y,
Ctrl+S save, G skip-gaps (reactive per-frame check against the live
model, gated on mpv not already seeking), +/-/\ zoom. A one-line
status strip above the timeline surfaces rejects and saves.

**Toolbar + chrome are in** (`main.cpp`): Cut / Set In / Set Out /
Cancel Segment / Delete Segment / Skip Gaps / Save buttons sharing the
keyboard's action lambdas, tooltips with shortcuts, window-title dirty
marker, persistent [VFR] indicator, minimum window size. From the
hand-test session (2026-08-23): Help button + F1 shortcut reference
(floating window, not a modal), video-extension filter on the open
dialog (sidecars restore by opening the video, matching the Python
app), a "Restored edits from sidecar." status on load, and failure
statuses drawn in red (all status text goes through one set_status
helper carrying an error flag), a shuttle direction/speed indicator
(<< 4x) next to the status while J/L shuttling, the toolbar split
into a top file-operations row (Open/Save/Export/Export Separate/
Help) and a bottom editing-actions row, and scrub seeks gated on mpv
being idle so the newest drag target wins instead of queueing behind
slow decodes (the old flood read as ~1 fps scrubbing on long-GOP
sources).

**Export is in** (`main.cpp` + nativefiledialog-extended v1.2.1 via
FetchContent, portal-backed on Linux, `NFD_PORTAL=ON`): Ctrl+E merged
(save dialog, suggested `<stem>_trimmed<ext>`, extension appended if
missing), Ctrl+Shift+E separate (folder picker + overwrite-confirmation
modal). The render runs on a worker thread through the cancellable
cutter API; a progress modal shows frames done / part label and Cancel
terminates ffmpeg in flight. Hardening from review: targets equivalent
to the source are refused (the render uses `-y`; picking the source in
the dialog would destroy it), NFD init failure disables dialogs and
skips NFD_Quit (the portal backend derefs its connection), dialogs run
between frames with playback paused (never inside NewFrame/Render),
gestures end when a modal opens, closing the window cancels and joins
the worker, the GOP scan runs at load (open-GOP sources must not
copy-splice). Exports write to hidden `.part` temp names (real
extension kept last so ffmpeg still infers the container) and rename
into place only after the whole export succeeded; cancel or failure
removes the temps, so no mix of new and stale outputs is left behind.

**Async load + Ctrl+O are in** (`main.cpp`): the probe + keyframe + GOP
scan runs on a worker (`scan_source`) behind a cancellable "Loading"
modal (cancel plumbed through `cutter::keyframes`/`is_open_gop`, which
throw `LoadCancelled`); the window opens immediately. The app starts
without a CLI path (an open dialog appears), and Ctrl+O opens another
file at runtime: the loaded state (Model, VideoInfo, keyframes, peaks,
timeline view, window title) swaps in only on a successful scan, with a
"Discard changes?" modal guarding unsaved edits. All UI is gated on a
loaded model (`std::optional<Model>`); toolbar disabled and keys inert
before the first load.

**Linux packaging + CI are in**: CMake installs the binary,
`packaging/trimmer.desktop`, and hicolor icons (PNGs committed,
rendered from the Python repo's single-sourced artwork, see
`packaging/icons/README.md`); default build type Release (1.6 MB
binary); the window sets app id / WM class "trimmer" via GLFW 3.4
hints (guarded, so builds against GLFW 3.3 simply skip them) so the
desktop icon resolves from the installed entry on Wayland/X11.
`packaging/PKGBUILD` (AUR; sha256 pinned at v0.2.0) was validated
with a local makepkg run.
`.github/workflows/ci.yml` builds + tests on ubuntu-24.04 against
system shared libs (matches the AUR build). `release.yml` (v* tags +
workflow_dispatch; dispatch runs only upload an artifact, a GitHub
Release appears on tag) ships a **plain static tarball** (the maintainer's
explicit choice over AppImage): `packaging/build-static-deps.sh`
builds pinned static glfw/epoxy/ffmpeg-libs/libass/libplacebo/libmpv
(ffmpeg with `--disable-autodetect` so the feature set never depends
on the build machine; mpv without x11/wayland/vulkan, the app renders
via the render API; audio alsa-only), `-DTRIMMER_STATIC_DEPS=ON` links
them via pkg-config --static, and BtbN static ffmpeg/ffprobe exes sit
next to the binary (next-to-exe lookup). Verified: CI green (deps
cached by script hash), artifact runs on Arch, 33 MB binary, only
desktop-base dynamic deps, decoy-PATH test proved bundled ffmpeg wins.
Gotcha for tests: GLFW/libdecor pulls GTK in-process on Wayland, so
running with a broken PATH crashes in gdk-pixbuf's bwrap sandbox
before the app even starts; that's the desktop, not the app.

**Windows port: dropped** (2026-08-18; no machine to test on). The
work-in-progress stays parked on the `windows-port` branch for any
future contributor: subprocess CreateProcess engine, paths/stat/mkdtemp
platform branches, ~30% of the total effort. Its WIP commit message
lists the seven confirmed review findings to fix before it could merge;
a UTF-8 active-code-page manifest, a windres icon resource, a Windows
CI job, and the whole build/packaging story were never started.
Rebase warning (the branch base is pre-v0.2.0, 20 commits behind at
release): the branch splits subprocess.cpp into _posix/_win engines,
and its POSIX copy predates three fixes that landed on main afterwards
and must be carried into the split, not lost in conflict resolution:
the O_CLOEXEC pipe rework in subprocess.cpp (cross-thread fork/fd
race), the MPEG-1/2 encoder mapping + cancellable concat in
cutter.cpp, and the .peaks size validation in waveform.cpp.

**Review sweep done** (2026-08-21): four parallel reviewers over the
full tree, findings verified and fixed in one commit: subprocess pipe
fds O_CLOEXEC from birth (cross-thread fork could leak a write end and
hang the poll loop), .peaks bucket count validated against file size
before allocating, MPEG-1/2 export made functional (native encoders,
conservatively treated as open-GOP), .part commit rollback + cancellable
concat, editing keys inert during live timeline gestures, sidecar range
check, PKGBUILD git/dbus deps + offline build(), json URL_HASH pinned,
assert_supported tests. Interactive validation on scale-1/scale-2
Hyprland monitors signed off (fixed along the way: double UI scaling,
frozen-app warning during dialogs, vertically mirrored video,
clip-bar click-to-jump).

**v0.2.0 released** (2026-08-23): full TESTING.md pass done as a joint
hand-test session (every export type verified frame-exact, including
against burnt-in frame counters; sidecar cross-checked byte-identical
with the Python app both ways). Tagged on 9cfe6ba, release tarball
published and verified (smoke + decoy-PATH on the downloaded asset).
Repo renamed trimmer-imgui -> Simple-Lossless-Video-Trimmer and flipped
public; the Python repo is public and archived as
Simple-Lossless-Video-Trimmer-python with a reference README. PKGBUILD
sha256 pinned from the public tag tarball, validated with a local
makepkg run.

**Staleness review** (2026-11-30, three months after v0.2.0, system
now on ffmpeg 9.1 / mpv 0.42 / glfw 3.5.1 / gcc 16): builds and unit
tests were still green, but checking exports by content instead of
frame count turned up findings 7 to 11 above; closed-GOP H.264/HEVC in
mkv with B-frames, open-GOP H.264, and every .ts/.mpg source had been
exporting wrong frames. Also fixed: closing the window with unsaved
edits now asks (Save / Discard / Cancel, as the Python app does), a
merged export whose name gained an extension confirms before replacing
an existing file, the sidecar is written via temp file + rename,
export intermediates live in a hidden dir next to the output instead
of a tmpfs /tmp, children get /dev/null as stdin (ffmpeg read keys
from the launching terminal), a failed `.peaks` write no longer
discards the waveform, the window hides before shutdown joins, a CLI
path is made absolute (ffmpeg read `-clip.mp4` as an option), and
bare-key shortcuts ignore Alt/Super chords. NFD moved to v1.3.0 (CMake
dropped the old minimum-version syntax; 1.4 would add a
wayland-protocols dependency). CI gained an Arch container job (the
AUR toolchain; Ubuntu keeps covering ffmpeg 6.1) and release.yml pins
the bundled BtbN ffmpeg to a checksummed release-branch build and runs
the export test against it. The PKGBUILD lists the four FetchContent
deps in `source=()` with checksums and configures in build()
(prepare() gets no makepkg flags, which cost the binary its
RELRO/fortify hardening); it builds with the network unshared.

**Known limitation**: audio is cut at packet granularity, so each join
carries a 1-2 frame (20-40 ms) audio overlap. mp4/mkv muxers absorb it;
a `.ts` output keeps the non-monotonic timestamps (players cope,
`ffmpeg -f null` warns). No drift accumulates.

**v0.2.1 released** (2026-11-30): PR #20 merged, tagged, release
tarball published and smoke-tested (bundled ffmpeg n9.0.2). PKGBUILD
pinned to the v0.2.1 tarball and built with the network unshared
(tests included), namcap clean apart from the two exec-only deps. The
AUR repo is prepared in the sibling dir
`../aur-simple-lossless-video-trimmer` (PKGBUILD + .SRCINFO, branch
master, remote ssh://aur@aur.archlinux.org/simple-lossless-video-trimmer.git),
same layout as aur-c64uv / aur-superfar; the maintainer runs the push
(the AUR key has a passphrase). Not hand-tested before the tag: the
close prompt, the merged-export overwrite modal, dialogs on NFD 1.3.0.

**Per release**: bump the version in CMakeLists.txt, tag, wait for
release.yml, pin the tag tarball's sha256 in `packaging/PKGBUILD`,
`makepkg -f` + namcap in a scratch dir, copy the PKGBUILD to the AUR
clone, `makepkg --printsrcinfo > .SRCINFO`, commit there.
