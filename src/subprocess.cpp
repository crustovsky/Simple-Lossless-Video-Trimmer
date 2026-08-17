// Platform-independent wrappers over the per-platform engine
// (subprocess_posix.cpp / subprocess_win.cpp).

#include "subprocess.h"

namespace subprocess {

std::string join(const std::vector<std::string> &cmd) {
    std::string s;
    for (const std::string &a : cmd) {
        if (!s.empty())
            s += ' ';
        s += a;
    }
    return s;
}

RunResult run(const std::vector<std::string> &cmd) {
    return detail::run_impl(cmd, nullptr, nullptr, nullptr);
}

RunResult run_sink(
    const std::vector<std::string> &cmd,
    const std::function<void(std::string_view)> &on_stdout_data,
    const std::atomic<bool> *cancel, bool *cancelled) {
    return detail::run_impl(cmd, on_stdout_data, cancel, cancelled);
}

RunResult run_streaming(
    const std::vector<std::string> &cmd,
    const std::function<void(std::string_view)> &on_stdout_line,
    const std::atomic<bool> *cancel, bool *cancelled) {
    std::string captured, line_buf;
    auto on_data = [&](std::string_view chunk) {
        captured.append(chunk);
        if (!on_stdout_line)
            return;
        line_buf.append(chunk);
        size_t nl;
        while ((nl = line_buf.find('\n')) != std::string::npos) {
            on_stdout_line(std::string_view(line_buf.data(), nl));
            line_buf.erase(0, nl + 1);
        }
    };
    RunResult r = detail::run_impl(cmd, on_data, cancel, cancelled);
    r.out = std::move(captured);
    return r;
}

}  // namespace subprocess
