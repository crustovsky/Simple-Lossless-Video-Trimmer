#include "subprocess.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <stdexcept>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

namespace subprocess {

namespace {

struct Pipe {
    int r = -1, w = -1;
    Pipe() {
        int fds[2];
        if (pipe(fds) != 0)
            throw std::runtime_error("pipe() failed");
        r = fds[0];
        w = fds[1];
        fcntl(r, F_SETFD, FD_CLOEXEC);
    }
};

}  // namespace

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
    return run_streaming(cmd, nullptr, nullptr, nullptr);
}

RunResult run_streaming(
    const std::vector<std::string> &cmd,
    const std::function<void(std::string_view)> &on_stdout_line,
    const std::atomic<bool> *cancel, bool *cancelled) {
    Pipe out_pipe, err_pipe;

    std::vector<char *> argv;
    argv.reserve(cmd.size() + 1);
    for (const std::string &a : cmd)
        argv.push_back(const_cast<char *>(a.c_str()));
    argv.push_back(nullptr);

    pid_t pid = fork();
    if (pid < 0)
        throw std::runtime_error("fork() failed");
    if (pid == 0) {
        dup2(out_pipe.w, STDOUT_FILENO);
        dup2(err_pipe.w, STDERR_FILENO);
        close(out_pipe.w);
        close(err_pipe.w);
        execvp(argv[0], argv.data());
        std::fprintf(stderr, "exec %s: %s\n", argv[0], std::strerror(errno));
        _exit(127);
    }
    close(out_pipe.w);
    close(err_pipe.w);

    RunResult result{0, "", ""};
    std::string line_buf;
    bool terminated = false;
    struct Stream {
        int fd;
        std::string *sink;
        bool is_stdout;
    } streams[2] = {{out_pipe.r, &result.out, true},
                    {err_pipe.r, &result.err, false}};
    int open_count = 2;

    while (open_count > 0) {
        if (cancel && cancel->load() && !terminated) {
            kill(pid, SIGTERM);
            terminated = true;
        }
        pollfd fds[2];
        int n = 0;
        for (Stream &s : streams)
            if (s.fd >= 0)
                fds[n++] = {s.fd, POLLIN, 0};
        if (poll(fds, n, 200) < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        n = 0;
        for (Stream &s : streams) {
            if (s.fd < 0)
                continue;
            pollfd &pfd = fds[n++];
            if (!(pfd.revents & (POLLIN | POLLHUP)))
                continue;
            char buf[8192];
            ssize_t got = read(s.fd, buf, sizeof buf);
            if (got > 0) {
                s.sink->append(buf, static_cast<size_t>(got));
                if (s.is_stdout && on_stdout_line && !terminated) {
                    line_buf.append(buf, static_cast<size_t>(got));
                    size_t nl;
                    while ((nl = line_buf.find('\n')) != std::string::npos) {
                        on_stdout_line(
                            std::string_view(line_buf.data(), nl));
                        line_buf.erase(0, nl + 1);
                    }
                }
            } else if (got == 0 || (got < 0 && errno != EINTR)) {
                close(s.fd);
                s.fd = -1;
                open_count--;
            }
        }
    }

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (WIFEXITED(status))
        result.status = WEXITSTATUS(status);
    else if (WIFSIGNALED(status))
        result.status = 128 + WTERMSIG(status);
    if (cancelled)
        *cancelled = terminated;
    return result;
}

}  // namespace subprocess
