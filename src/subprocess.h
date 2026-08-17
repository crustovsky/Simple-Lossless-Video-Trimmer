// Minimal child-process runner for ffmpeg/ffprobe invocations.
//
// Two engines behind one interface: fork/exec + pipes on POSIX
// (subprocess_posix.cpp), CreateProcess + CREATE_NO_WINDOW on Windows
// (subprocess_win.cpp; a windowed app pops a console per child otherwise,
// see the Python app's paths.NO_WINDOW).

#pragma once

#include <atomic>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace subprocess {

struct RunResult {
    int status;       // exit code; 128+signal when killed by a signal
    std::string out;  // captured stdout
    std::string err;  // captured stderr
};

// Run to completion, capturing stdout and stderr. Throws std::runtime_error
// only on spawn failure; a nonzero exit is reported via status.
RunResult run(const std::vector<std::string> &cmd);

// As run(), but calls on_stdout_line for each complete stdout line as it
// arrives, and terminates the child (SIGTERM) when *cancel becomes true,
// setting *cancelled. Any of on_stdout_line / cancel / cancelled may be
// null.
RunResult run_streaming(
    const std::vector<std::string> &cmd,
    const std::function<void(std::string_view)> &on_stdout_line,
    const std::atomic<bool> *cancel, bool *cancelled);

// As run(), but streams raw stdout chunks to on_stdout_data instead of
// capturing them (result.out stays empty; stderr is still captured). For
// large binary output such as decoded PCM. Cancellation as in
// run_streaming.
RunResult run_sink(const std::vector<std::string> &cmd,
                   const std::function<void(std::string_view)> &on_stdout_data,
                   const std::atomic<bool> *cancel = nullptr,
                   bool *cancelled = nullptr);

// For error messages: the command as one shell-style string.
std::string join(const std::vector<std::string> &cmd);

namespace detail {

// The per-platform engine behind the run* wrappers (subprocess_posix.cpp /
// subprocess_win.cpp): capture stderr, stream raw stdout chunks to
// on_stdout_data (or capture them into the result when null), terminate
// the child when *cancel becomes true.
RunResult run_impl(
    const std::vector<std::string> &cmd,
    const std::function<void(std::string_view)> &on_stdout_data,
    const std::atomic<bool> *cancel, bool *cancelled);

}  // namespace detail

}  // namespace subprocess
