# Simple Lossless Video Trimmer

A focused video trimmer, rewritten in C++ / Dear ImGui from the
[Python original](https://github.com/crustovsky/Simple-Lossless-Video-Trimmer-python)
(archived as the reference implementation). Load a long recording, cut
it on a single-track timeline, export losslessly where possible.

![The trimmer with a 43-minute recording loaded: video preview, toolbar, and a timeline with four kept segments over the waveform](docs/screenshot.png)

Status: feature-complete against the Python reference on Linux. Load
(async, cancellable), embedded mpv preview, razor cuts, frame-accurate
in/out trimming, waveform, skip-gaps preview, undo/redo, JSON sidecar
(byte-compatible with the Python app), smart-render export (merged and
separate) with a cancellable progress modal. Linux-only; a Windows port
is not planned, though PRs are welcome (a partial port of the
subprocess/paths layer is parked on the `windows-port` branch). See
CLAUDE.md for the port map and the export-pipeline findings carried
over from the Python implementation.

## Build

```sh
cmake -B build -G Ninja
cmake --build build
./build/trimmer [VIDEO]
```

Needs: cmake, ninja, git, a C++20 compiler, pkg-config, glfw, libmpv,
libepoxy, and dbus for the portal file dialogs (on Arch: `glfw mpv
libepoxy dbus`; on Debian/Ubuntu: `libdbus-1-dev`). Dear ImGui, nlohmann-json,
Catch2, and nativefiledialog-extended are fetched at configure time.
ffmpeg/ffprobe are runtime dependencies, resolved from `PATH` (or
`TRIMMER_FFMPEG` / `TRIMMER_FFPROBE` overrides).

Tests: `ctest --test-dir build` (model, cutter planning, waveform; the
frame-exactness guards ported from the Python suite), plus `export_e2e`,
which cuts generated clips with the installed ffmpeg and checks every
exported frame against the source (skipped when ffmpeg lacks
libx264/libx265).

## Supported sources

Video H.264, HEVC or MPEG-1/2 with AAC, AC-3, E-AC-3, MP3 or MP2 audio,
in mp4, mov or mkv. Constant frame rate is assumed (a VFR file loads
with a warning). Exports carry the first video stream and the audio;
subtitle and data tracks are left out, and the app says so at load.

MPEG-TS and MPEG-PS recordings (`.ts`, `.m2ts`, `.mpg`) are refused:
ffmpeg cannot seek them frame-exactly. Remux first, which is lossless
and takes seconds: `ffmpeg -i in.ts -c copy out.mkv`.

Open-GOP sources and MPEG-1/2 video re-encode each kept segment whole
instead of stream-copying the middle.

## Install

```sh
cmake --install build          # binary, .desktop, hicolor icons
```

`packaging/PKGBUILD` builds an Arch package (dynamic, tiny). Releases
carry a self-contained `linux-x86_64` tarball: `trimmer` with
glfw/epoxy/libmpv (and its ffmpeg/libass/libplacebo closure) linked
statically, plus static `ffmpeg`/`ffprobe` executables next to it,
found via the next-to-exe lookup. Remaining runtime deps are
desktop-base libs only (glibc ≥ 2.39, GL, fontconfig/freetype,
alsa/pulse, dbus). Built by `packaging/build-static-deps.sh` +
`-DTRIMMER_STATIC_DEPS=ON`.

## License

GPL-3.0-or-later, same as the original (bundling GPL builds of
ffmpeg/libmpv stays a non-issue).
