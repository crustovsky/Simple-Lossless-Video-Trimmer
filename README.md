# trimmer-imgui

C++ / Dear ImGui rewrite of [Simple-Lossless-Video-Trimmer](../Simple-Lossless-Video-Trimmer):
a focused video trimmer. Load a long recording, cut it on a single-track
timeline, export losslessly where possible.

Working name; if the rewrite reaches parity it takes over the original name
and the Python repo gets archived with a pointer.

Status: scaffold only. The spike (mpv render API into an ImGui window plus a
scrubbable timeline) has not started yet. See CLAUDE.md for the full plan,
the port map, and the export-pipeline findings carried over from the Python
implementation.

## Build

```sh
cmake -B build -G Ninja
cmake --build build
./build/trimmer
```

Needs: cmake, ninja, a C++20 compiler, glfw, libmpv (headers included; on
Arch: `glfw mpv`). Dear ImGui is fetched at configure time. ffmpeg/ffprobe
are runtime dependencies, resolved from PATH in dev.

## License

GPL-3.0-or-later, same as the original (bundling GPL builds of
ffmpeg/libmpv stays a non-issue).
