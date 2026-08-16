#include "paths.h"

#include <cstdlib>
#include <filesystem>
#include <sstream>
#include <stdexcept>

#include <unistd.h>

namespace fs = std::filesystem;

namespace paths {

namespace {

std::string env_override_var(const std::string &name) {
    if (name == "ffmpeg")
        return "TRIMMER_FFMPEG";
    if (name == "ffprobe")
        return "TRIMMER_FFPROBE";
    return "";
}

bool executable_file(const fs::path &p) {
    std::error_code ec;
    return fs::is_regular_file(p, ec) && access(p.c_str(), X_OK) == 0;
}

// Directory of the running executable, for packaged builds that ship the
// binaries alongside the app. (Windows/macOS variants come with those
// ports.)
fs::path exe_dir() {
#ifdef __linux__
    std::error_code ec;
    fs::path exe = fs::read_symlink("/proc/self/exe", ec);
    if (!ec)
        return exe.parent_path();
#endif
    return {};
}

}  // namespace

std::string binary_path(const std::string &name) {
    std::string var = env_override_var(name);
    if (const char *override_ = var.empty() ? nullptr : std::getenv(var.c_str());
        override_ && *override_) {
        if (!fs::is_regular_file(override_))
            throw std::runtime_error(name + " override does not exist: " +
                                     override_);
        return override_;
    }

    if (fs::path dir = exe_dir(); !dir.empty()) {
        fs::path bundled = dir / name;
        if (executable_file(bundled))
            return bundled.string();
    }

    if (const char *path_env = std::getenv("PATH")) {
        std::istringstream dirs(path_env);
        std::string dir;
        while (std::getline(dirs, dir, ':')) {
            if (dir.empty())
                continue;
            fs::path candidate = fs::path(dir) / name;
            if (executable_file(candidate))
                return candidate.string();
        }
    }
    throw std::runtime_error("Could not find '" + name +
                             "' on PATH. Install it or set " +
                             (var.empty() ? "the override env var" : var) +
                             ".");
}

}  // namespace paths
