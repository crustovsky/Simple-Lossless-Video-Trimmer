// Single place to resolve external binary paths.
//
// Resolution order: env override, then next to the executable (packaged
// builds ship ffmpeg/ffprobe alongside the app), then PATH. Call sites
// never change between dev and packaged runs. No libmpv equivalent is
// needed here: unlike python-mpv, we link libmpv directly.

#pragma once

#include <string>

namespace paths {

// Absolute path to an external binary ("ffmpeg", "ffprobe"); throws
// std::runtime_error when it can't be found.
std::string binary_path(const std::string &name);

}  // namespace paths
