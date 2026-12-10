#include "subprocess.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/select.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

namespace shoremeter {

namespace {

void closeQuiet(int fd) {
    if (fd >= 0) ::close(fd);
}

}  // namespace

ProcessResult runElfControlled(const std::string& elf_path,
                               const std::string& input_bytes,
                               size_t max_output_bytes,
                               int timeout_seconds) {
    ProcessResult result;

    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (::pipe(in_pipe) != 0 || ::pipe(out_pipe) != 0 || ::pipe(err_pipe) != 0) {
        closeQuiet(in_pipe[0]); closeQuiet(in_pipe[1]);
        closeQuiet(out_pipe[0]); closeQuiet(out_pipe[1]);
        closeQuiet(err_pipe[0]); closeQuiet(err_pipe[1]);
        return result;
    }

    pid_t pid = ::fork();
    if (pid < 0) {
        closeQuiet(in_pipe[0]); closeQuiet(in_pipe[1]);
        closeQuiet(out_pipe[0]); closeQuiet(out_pipe[1]);
        closeQuiet(err_pipe[0]); closeQuiet(err_pipe[1]);
        return result;
    }

    if (pid == 0) {
        // 子进程：重定向标准流后 exec 样本 ELF。
        ::dup2(in_pipe[0], STDIN_FILENO);
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::dup2(err_pipe[1], STDERR_FILENO);
        closeQuiet(in_pipe[0]); closeQuiet(in_pipe[1]);
        closeQuiet(out_pipe[0]); closeQuiet(out_pipe[1]);
        closeQuiet(err_pipe[0]); closeQuiet(err_pipe[1]);

        // 裁剪环境：不继承调用方的 LD_PRELOAD 等变量。
        const char* path = ::getenv("PATH");
        ::clearenv();
        if (path) ::setenv("PATH", path, 1);
        ::setenv("LANG", "C", 1);

        ::execl(elf_path.c_str(), elf_path.c_str(), static_cast<char*>(nullptr));
        _exit(127);  // exec 失败
    }

    closeQuiet(in_pipe[0]);
    closeQuiet(out_pipe[1]);
    closeQuiet(err_pipe[1]);

    // 全部设为非阻塞：stdin 写入与 stdout/stderr 读取同轮进行，
    // 避免“先写满输入再读输出”在管道缓冲处死锁。
    fcntl(in_pipe[1], F_SETFL, O_NONBLOCK);
    fcntl(out_pipe[0], F_SETFL, O_NONBLOCK);
    fcntl(err_pipe[0], F_SETFL, O_NONBLOCK);

    size_t input_off = 0;
    bool input_open = true;
    bool out_open = true, err_open = true;
    bool child_dead = false;
    int wait_status = 0;
    std::string err_buf, line_buf;
    size_t total_out = 0;

    timeval start{};
    ::gettimeofday(&start, nullptr);

    auto appendOutput = [&](const char* chunk, ssize_t n) {
        total_out += static_cast<size_t>(n);
        if (total_out > max_output_bytes) {
            result.output_corrupt = true;
            return;  // 超限内容丢弃，但仍把进程读完
        }
        line_buf.append(chunk, static_cast<size_t>(n));
        size_t pos;
        while ((pos = line_buf.find('\n')) != std::string::npos) {
            std::string line = line_buf.substr(0, pos);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            result.stdout_lines.push_back(line);
            line_buf = line_buf.substr(pos + 1);
        }
        if (line_buf.size() > 1u << 20) result.output_corrupt = true;
    };

    while ((input_open || out_open || err_open) && !child_dead) {
        // 每轮先非阻塞收尸：子进程可能在管道 EOF 前已退出，
        // 否则父进程会守着自己仍打开的写端无限等待。
        pid_t r = ::waitpid(pid, &wait_status, WNOHANG);
        if (r == pid) {
            child_dead = true;
            break;
        }
        fd_set wfds, rfds;
        FD_ZERO(&wfds);
        FD_ZERO(&rfds);
        int maxfd = -1;
        if (input_open) {
            FD_SET(in_pipe[1], &wfds);
            maxfd = std::max(maxfd, in_pipe[1]);
        }
        if (out_open) {
            FD_SET(out_pipe[0], &rfds);
            maxfd = std::max(maxfd, out_pipe[0]);
        }
        if (err_open) {
            FD_SET(err_pipe[0], &rfds);
            maxfd = std::max(maxfd, err_pipe[0]);
        }
        timeval tv{};
        tv.tv_sec = 1;
        tv.tv_usec = 0;
        int sel = ::select(maxfd + 1, &rfds, &wfds, nullptr, &tv);
        if (sel < 0 && errno == EINTR) continue;

        timeval now{};
        ::gettimeofday(&now, nullptr);
        long elapsed_ms = (now.tv_sec - start.tv_sec) * 1000 +
                          (now.tv_usec - start.tv_usec) / 1000;
        if (elapsed_ms > timeout_seconds * 1000L) {
            result.timed_out = true;
            ::kill(pid, SIGKILL);
            break;
        }

        if (input_open && FD_ISSET(in_pipe[1], &wfds)) {
            ssize_t n = ::write(in_pipe[1], input_bytes.data() + input_off,
                                input_bytes.size() - input_off);
            if (n > 0) {
                input_off += static_cast<size_t>(n);
                if (input_off == input_bytes.size()) {
                    closeQuiet(in_pipe[1]);
                    input_open = false;
                }
            } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK ||
                                 errno == EINTR)) {
                // 管道暂满：保持写端，下一轮 select 再写。
            } else {
                // 子进程提前关闭 stdin：停止写入，交给退出码与已读输出。
                closeQuiet(in_pipe[1]);
                input_open = false;
            }
        }

        if (out_open && FD_ISSET(out_pipe[0], &rfds)) {
            char chunk[8192];
            ssize_t n = ::read(out_pipe[0], chunk, sizeof(chunk));
            if (n > 0) {
                appendOutput(chunk, n);
            } else if (n == 0) {
                out_open = false;
            } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                out_open = false;
            }
        }
        if (err_open && FD_ISSET(err_pipe[0], &rfds)) {
            char chunk[4096];
            ssize_t n = ::read(err_pipe[0], chunk, sizeof(chunk));
            if (n > 0) {
                err_buf.append(chunk, static_cast<size_t>(n));
                if (err_buf.size() > (1u << 16))
                    err_buf.erase(0, err_buf.size() - (1u << 16));
            } else if (n == 0) {
                err_open = false;
            } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                err_open = false;
            }
        }
    }
    // 子进程已退出但管道可能还有残留：用 select 等到可读/EOF 再排空，
    // 不能在非阻塞管道上裸 read，否则 EAGAIN 会变成忙等。
    if (child_dead) {
        char chunk[8192];
        while (out_open) {
            fd_set rf;
            FD_ZERO(&rf);
            FD_SET(out_pipe[0], &rf);
            timeval t{1, 0};
            int s = ::select(out_pipe[0] + 1, &rf, nullptr, nullptr, &t);
            if (s <= 0) break;  // EOF 或无更多数据
            ssize_t n = ::read(out_pipe[0], chunk, sizeof(chunk));
            if (n > 0) appendOutput(chunk, n);
            else break;
        }
        while (err_open) {
            fd_set rf;
            FD_ZERO(&rf);
            FD_SET(err_pipe[0], &rf);
            timeval t{1, 0};
            int s = ::select(err_pipe[0] + 1, &rf, nullptr, nullptr, &t);
            if (s <= 0) break;
            char chunk[4096];
            ssize_t n = ::read(err_pipe[0], chunk, sizeof(chunk));
            if (n > 0) err_buf.append(chunk, static_cast<size_t>(n));
            else break;
        }
    }
    if (!line_buf.empty()) {
        if (line_buf.back() == '\r') line_buf.pop_back();
        result.stdout_lines.push_back(line_buf);
    }
    closeQuiet(in_pipe[1]);
    closeQuiet(out_pipe[0]);
    closeQuiet(err_pipe[0]);

    int status = wait_status;
    if (!child_dead) {
        pid_t waited = 0;
        do {
            waited = ::waitpid(pid, &status, 0);
        } while (waited < 0 && errno == EINTR);
    }
    if (WIFEXITED(status)) {
        result.exit_code = WEXITSTATUS(status);
        result.exec_ok = result.exit_code != 127;
    } else if (WIFSIGNALED(status)) {
        result.term_signal = WTERMSIG(status);
        result.exec_ok = true;
    }

    // 夹具契约是纯文本 CSV：含非 ASCII 字节即标记损坏。
    for (const std::string& line : result.stdout_lines) {
        for (char c : line) {
            if (static_cast<unsigned char>(c) >= 0x80) {
                result.output_corrupt = true;
                break;
            }
        }
        if (result.output_corrupt) break;
    }

    // stderr 只留最后 8 行。
    std::vector<std::string> all_err;
    size_t pos = 0;
    while (true) {
        size_t nl = err_buf.find('\n', pos);
        if (nl == std::string::npos) {
            if (pos < err_buf.size()) all_err.push_back(err_buf.substr(pos));
            break;
        }
        all_err.push_back(err_buf.substr(pos, nl - pos));
        pos = nl + 1;
    }
    size_t keep = std::min<size_t>(8, all_err.size());
    result.stderr_tail.assign(all_err.end() - static_cast<long>(keep), all_err.end());

    return result;
}

}  // namespace shoremeter
