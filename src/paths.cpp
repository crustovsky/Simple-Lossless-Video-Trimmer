#include "paths.h"

#include <cstdlib>
#include <filesystem>
#include <sstream>
#include <stdexcept>

#ifdef _WIN32
#include "winstr.h"
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace paths {

namespace {

#ifdef _WIN32
constexpr char PATH_SEP = ';';
constexpr const char *EXE_SUFFIX = ".exe";
#else
constexpr char PATH_SEP = ':';
constexpr const char *EXE_SUFFIX = "";
#endif

std::string env_override_var(const std::string &name) {
    if (name == "ffmpeg")
        return "TRIMMER_FFMPEG";
    if (name == "ffprobe")
        return "TRIMMER_FFPROBE";
    return "";
}

bool executable_file(const fs::path &p) {
    std::error_code ec;
#ifdef _WIN32
    return fs::is_regular_file(p, ec);
#else
    return fs::is_regular_file(p, ec) && access(p.c_str(), X_OK) == 0;
#endif
}

// Directory of the running executable, for packaged builds that ship the
// binaries alongside the app.
fs::path exe_dir() {
#ifdef _WIN32
    wchar_t buf[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH)
        return fs::path(buf).parent_path();
#elif defined(__linux__)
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

    std::string file = name + EXE_SUFFIX;

    if (fs::path dir = exe_dir(); !dir.empty()) {
        fs::path bundled = dir / file;
        if (executable_file(bundled))
            return bundled.string();
    }

    if (const char *path_env = std::getenv("PATH")) {
        std::istringstream dirs(path_env);
        std::string dir;
        while (std::getline(dirs, dir, PATH_SEP)) {
            if (dir.empty())
                continue;
            fs::path candidate = fs::path(dir) / file;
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
