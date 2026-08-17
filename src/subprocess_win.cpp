// Windows engine: CreateProcess + CREATE_NO_WINDOW, pipe polling via
// PeekNamedPipe (keeps the stdout callback on the calling thread, matching
// the POSIX engine), TerminateProcess on cancel (ffmpeg gets no chance to
// finalize output, same practical effect as the POSIX SIGTERM for us).

#ifdef _WIN32

#include "subprocess.h"

#include <algorithm>
#include <stdexcept>

#include "winstr.h"

namespace subprocess::detail {

namespace {

// Quote one argument per the MSVC runtime's command-line parsing rules:
// backslashes are literal except when they precede a double quote.
void append_quoted(std::wstring &cl, const std::wstring &arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\"") == std::wstring::npos) {
        cl += arg;
        return;
    }
    cl += L'"';
    size_t backslashes = 0;
    for (wchar_t c : arg) {
        if (c == L'\\') {
            backslashes++;
            continue;
        }
        if (c == L'"')
            cl.append(backslashes * 2 + 1, L'\\');
        else
            cl.append(backslashes, L'\\');
        backslashes = 0;
        cl += c;
    }
    cl.append(backslashes * 2, L'\\');
    cl += L'"';
}

struct Handle {
    HANDLE h = nullptr;
    ~Handle() {
        if (h)
            CloseHandle(h);
    }
    void reset() {
        if (h)
            CloseHandle(h);
        h = nullptr;
    }
};

}  // namespace

RunResult run_impl(
    const std::vector<std::string> &cmd,
    const std::function<void(std::string_view)> &on_stdout_data,
    const std::atomic<bool> *cancel, bool *cancelled) {
    std::wstring cmdline;
    for (const std::string &a : cmd) {
        if (!cmdline.empty())
            cmdline += L' ';
        append_quoted(cmdline, win::widen(a));
    }

    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    Handle out_r, out_w, err_r, err_w;
    if (!CreatePipe(&out_r.h, &out_w.h, &sa, 0) ||
        !CreatePipe(&err_r.h, &err_w.h, &sa, 0))
        throw std::runtime_error("CreatePipe failed");
    SetHandleInformation(out_r.h, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(err_r.h, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);  // null in a GUI app
    si.hStdOutput = out_w.h;
    si.hStdError = err_w.h;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        throw std::runtime_error("Could not start " + cmd[0] + " (error " +
                                 std::to_string(GetLastError()) + ")");
    CloseHandle(pi.hThread);
    Handle process{pi.hProcess};
    // Close our copies of the write ends so the read side sees EOF
    // (ERROR_BROKEN_PIPE) once the child exits.
    out_w.reset();
    err_w.reset();

    RunResult result{0, "", ""};
    bool terminated = false;
    struct Stream {
        HANDLE h;
        std::string *sink;
        bool is_stdout;
    } streams[2] = {{out_r.h, &result.out, true},
                    {err_r.h, &result.err, false}};
    int open_count = 2;
    char buf[65536];

    while (open_count > 0) {
        if (cancel && cancel->load() && !terminated) {
            TerminateProcess(process.h, 1);
            terminated = true;
        }
        bool activity = false;
        for (Stream &s : streams) {
            if (!s.h)
                continue;
            DWORD avail = 0;
            if (!PeekNamedPipe(s.h, nullptr, 0, nullptr, &avail, nullptr)) {
                s.h = nullptr;  // write end closed and drained
                open_count--;
                continue;
            }
            if (avail == 0)
                continue;
            DWORD got = 0;
            DWORD want = std::min<DWORD>(avail, sizeof buf);
            if (!ReadFile(s.h, buf, want, &got, nullptr) || got == 0) {
                s.h = nullptr;
                open_count--;
                continue;
            }
            std::string_view chunk(buf, got);
            if (s.is_stdout && on_stdout_data) {
                if (!terminated)
                    on_stdout_data(chunk);
            } else {
                s.sink->append(chunk);
            }
            activity = true;
        }
        if (!activity && open_count > 0)
            WaitForSingleObject(process.h, 50);  // idle wait, not busy-spin
    }

    while (WaitForSingleObject(process.h, 200) == WAIT_TIMEOUT) {
        if (cancel && cancel->load() && !terminated) {
            TerminateProcess(process.h, 1);
            terminated = true;
        }
    }
    DWORD code = 0;
    GetExitCodeProcess(process.h, &code);
    result.status = static_cast<int>(code);
    if (cancelled)
        *cancelled = terminated;
    return result;
}

}  // namespace subprocess::detail

#endif  // _WIN32
