// Running programs on Linux and macOS (process.hpp): fork and exec, output to
// files, each build tool the leader of its own process group so it and
// anything it starts end together.
#include "process.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__linux__)
#include <poll.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#elif defined(__APPLE__)
#include <sys/event.h>
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <utility>

extern char** environ;

namespace qilin::launcher {

std::string system_message(unsigned long code) { return std::strerror(static_cast<int>(code)); }

namespace {

// Quoted for a POSIX shell: as it is when it's plain, else in single quotes.
std::string shell_quote(std::string_view s) {
    if (!s.empty() && s.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_./=:+,@%") == std::string_view::npos)
        return std::string(s);
    std::string out = "'";
    for (const char c : s) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    return out + "'";
}

// The build tools still running (each its own process group).
std::mutex g_mutex;
std::set<int> g_tools;
// Counts stop_build_tools() calls: a tool forked while one ran (before it was in g_tools) is
// stopped as soon as it is added, as Windows' generation check does.
std::atomic<unsigned> g_stops{0};
#if !defined(__linux__)
std::mutex g_fork_mutex;  // create close-on-exec descriptors and fork without inheriting another worker's handles
#endif

}  // namespace

std::string describe_command(const Command& command) {
    std::string text = shell_quote(command.exe.filename().string());
    for (const std::string& a : command.args) text += " " + shell_quote(a);
    return text;
}

std::string describe_exit(unsigned long code) {
    if (code > 128 && code < 128 + 65) {
        const int sig = static_cast<int>(code - 128);
        const char* name = strsignal(sig);
        return "signal " + std::to_string(sig) + (name ? std::string(" (") + name + ")" : std::string());
    }
    return "exit code " + std::to_string(code);
}

std::expected<Process, std::string> Process::start(const Command& command) {
    if (command.exe.empty()) return std::unexpected("no program was specified");
    if (auto valid = detail::validate_command(command); !valid) return std::unexpected(valid.error());
    const unsigned stops = g_stops.load();
    // Everything the child needs is made before the fork: after it, in a
    // program with threads, only async-signal-safe calls are allowed.
    const std::string exe = command.exe.string();
    std::vector<std::string> args_text;
    args_text.push_back(exe);
    for (const std::string& a : command.args) args_text.push_back(a);
    std::vector<char*> argv;
    for (std::string& a : args_text) argv.push_back(a.data());
    argv.push_back(nullptr);

    std::map<std::string_view, std::string_view, std::less<>> overrides;
    for (const auto& [name, value] : command.environment) overrides.insert_or_assign(name, value);
    std::vector<std::string> env_text;
    for (char** e = environ; e && *e; ++e) {
        const std::string_view entry(*e);
        if (!overrides.contains(entry.substr(0, entry.find('=')))) env_text.emplace_back(entry);
    }
    for (const auto& [name, value] : overrides) {
        std::string entry(name);
        entry.push_back('=');
        entry.append(value);
        env_text.push_back(std::move(entry));
    }
    std::vector<char*> envp;
    for (std::string& e : env_text) envp.push_back(e.data());
    envp.push_back(nullptr);

    // Check the working folder and target before opening any of the logs.
    if (!command.cwd.empty()) {
        struct stat folder{};
        if (stat(command.cwd.c_str(), &folder) != 0)
            return std::unexpected("can't open the program's working folder: " + std::string(std::strerror(errno)));
        if (!S_ISDIR(folder.st_mode))
            return std::unexpected("the program's working folder isn't a directory");
        if (access(command.cwd.c_str(), X_OK) != 0)
            return std::unexpected("can't enter the program's working folder: " + std::string(std::strerror(errno)));
    }
    const auto program = command.exe.is_relative() && !command.cwd.empty() ? command.cwd / command.exe : command.exe;
    struct stat program_info{};
    if (stat(program.c_str(), &program_info) != 0)
        return std::unexpected("can't start " + command.exe.filename().string() + ": " + std::strerror(errno));
    if (!S_ISREG(program_info.st_mode))
        return std::unexpected("can't start " + command.exe.filename().string() + ": the program isn't a regular file");
    if (access(program.c_str(), X_OK) != 0)
        return std::unexpected("can't start " + command.exe.filename().string() + ": " + std::strerror(errno));

    const int flags = O_WRONLY | O_CREAT | O_CLOEXEC | O_NONBLOCK | (command.append ? O_APPEND : 0);
    const int in = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (in < 0) return std::unexpected(std::string("can't open /dev/null: ") + std::strerror(errno));
    const auto open_log = [&](const std::filesystem::path& target) -> std::expected<int, std::string> {
        if (target.empty()) {
            const int fd = open("/dev/null", O_WRONLY | O_CLOEXEC);
            if (fd < 0) return std::unexpected(std::string("can't open /dev/null: ") + std::strerror(errno));
            return fd;
        }
        const int fd = open(target.c_str(), flags, 0644);
        if (fd < 0) return std::unexpected("can't write " + target.string() + ": " + std::strerror(errno));
        struct stat info{};
        if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) {
            close(fd);
            return std::unexpected("the child log isn't a regular file: " + target.string());
        }
        return fd;
    };
    const auto out_opened = open_log(command.out);
    if (!out_opened) {
        close(in);
        return std::unexpected(out_opened.error());
    }
    const int out = *out_opened;
    int err = out;
    std::error_code alias_error;
    if (!command.err.empty() && command.err != command.out &&
        (command.out.empty() || !std::filesystem::equivalent(command.out, command.err, alias_error))) {
        const auto err_opened = open_log(command.err);
        if (!err_opened) {
            close(out);
            close(in);
            return std::unexpected(err_opened.error());
        }
        err = *err_opened;
    }
    const std::string cwd = command.cwd.string();
    // A pipe that closes on exec: the child writes errno into it if exec fails.
    // It must be close-on-exec from the start: the build's workers start
    // compilers at once, and one forked between another's pipe() and its
    // fcntl() would keep that pipe's write end for its whole compile, so the
    // other's read below would wait for it. Linux makes it so in one call;
    // macOS has no pipe2, so pipe, flags and fork happen under one lock.
    int report[2];
#if defined(__linux__)
    std::unique_lock<std::mutex> fork_lock;
    if (pipe2(report, O_CLOEXEC) != 0) {
        const int e = errno;
        close(in);
        close(out);
        if (err != out) close(err);
        return std::unexpected(std::string("can't start a program: ") + std::strerror(e));
    }
#else
    std::unique_lock fork_lock(g_fork_mutex);
    if (pipe(report) != 0) {
        const int e = errno;
        close(in);
        close(out);
        if (err != out) close(err);
        return std::unexpected(std::string("can't start a program: ") + std::strerror(e));
    }
    if (fcntl(report[0], F_SETFD, FD_CLOEXEC) < 0 || fcntl(report[1], F_SETFD, FD_CLOEXEC) < 0) {
        const int e = errno;
        close(report[0]);
        close(report[1]);
        close(in);
        close(out);
        if (err != out) close(err);
        return std::unexpected(std::string("can't configure the child status pipe: ") + std::strerror(e));
    }
#endif

    const pid_t parent = getpid();
    const pid_t pid = fork();
    if (pid == 0) {
        const auto child_error = [&](int error) {
            ssize_t result;
            do { result = write(report[1], &error, sizeof error); } while (result < 0 && errno == EINTR);
            _exit(127);
        };
        if (command.build_tool) {
            if (setpgid(0, 0) != 0) child_error(errno);
#if defined(__linux__)
            if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0) child_error(errno);  // ends with the launcher
            if (getppid() != parent) child_error(ECANCELED);
#endif
        }
        if (command.low_priority) setpriority(PRIO_PROCESS, 0, 10);
        if (!cwd.empty() && chdir(cwd.c_str()) != 0) child_error(errno);
        if (!command.append) {
            if (!command.out.empty() && ftruncate(out, 0) != 0) child_error(errno);
            if (err != out && ftruncate(err, 0) != 0) child_error(errno);
        }
        if (dup2(in, 0) < 0 || dup2(out, 1) < 0 || dup2(err, 2) < 0) child_error(errno);
        // dup2 onto itself keeps close-on-exec. A launcher can start with standard descriptors closed.
        for (int fd = 0; fd <= 2; ++fd)
            if (fcntl(fd, F_SETFD, 0) != 0) child_error(errno);
        execve(exe.c_str(), argv.data(), envp.data());
        child_error(errno);
    }
    (void)parent;
    const int fork_errno = errno;
    if (fork_lock.owns_lock()) fork_lock.unlock();
    close(report[1]);
    close(in);
    close(out);
    if (err != out) close(err);
    if (pid < 0) {
        close(report[0]);
        return std::unexpected(std::string("can't start a program: ") + std::strerror(fork_errno));
    }
    if (command.build_tool) {
        setpgid(pid, pid);  // as the child does: whichever runs first
        const std::lock_guard lock(g_mutex);
        g_tools.insert(pid);
        if (g_stops.load() != stops) kill(-pid, SIGKILL);  // stopped while it was being started
    }
    int child_errno = 0;
    ssize_t got;
    do got = read(report[0], &child_errno, sizeof child_errno);
    while (got < 0 && errno == EINTR);
    const int pipe_error = errno;
    close(report[0]);
    Process p(pid, command.build_tool);
    if (got != 0) {
        if (got != static_cast<ssize_t>(sizeof child_errno)) {
            child_errno = got < 0 ? pipe_error : EIO;
            p.terminate();
        }
        p.wait();
        return std::unexpected("can't start " + command.exe.filename().string() + ": " + std::strerror(child_errno));
    }
    return p;
}

Process::Process(Process&& other) noexcept
    : pid_(std::exchange(other.pid_, -1)), exit_fd_(std::exchange(other.exit_fd_, -1)),
      build_tool_(other.build_tool_), monitor_attempted_(other.monitor_attempted_), done_(other.done_), code_(other.code_) {}

Process& Process::operator=(Process&& other) noexcept {
    if (this != &other) {
        release();
        pid_ = std::exchange(other.pid_, -1);
        exit_fd_ = std::exchange(other.exit_fd_, -1);
        build_tool_ = other.build_tool_;
        monitor_attempted_ = other.monitor_attempted_;
        done_ = other.done_;
        code_ = other.code_;
    }
    return *this;
}

Process::~Process() { release(); }

void Process::release() {
    if (pid_ >= 0 && !done_) {
        if (build_tool_) {
            terminate();
            wait();
        } else {
            running();  // reap an exited game while leaving a running one alone
        }
    }
    close_monitor();
}

void Process::close_monitor() {
    if (exit_fd_ >= 0) close(std::exchange(exit_fd_, -1));
}

namespace {

unsigned long exit_code(int status) {
    if (WIFEXITED(status)) return static_cast<unsigned long>(WEXITSTATUS(status));
    if (WIFSIGNALED(status)) return 128ul + static_cast<unsigned long>(WTERMSIG(status));
    return 255;
}

void forget_tool(int pid) {
    const std::lock_guard lock(g_mutex);
    g_tools.erase(pid);
}

}  // namespace

bool Process::running() {
    if (pid_ < 0 || done_) return false;
    int status = 0;
    pid_t r;
    do r = waitpid(pid_, &status, WNOHANG);
    while (r < 0 && errno == EINTR);  // a signal isn't its end (as wait() has it)
    if (r == 0) return true;
    done_ = true;
    close_monitor();
    code_ = r == pid_ ? exit_code(status) : 255;
    forget_tool(pid_);
    return false;
}

bool Process::running_after(unsigned milliseconds) {
    if (!running()) return false;
#if defined(__linux__) && defined(SYS_pidfd_open)
    if (!monitor_attempted_) {
        monitor_attempted_ = true;
        exit_fd_ = static_cast<int>(syscall(SYS_pidfd_open, pid_, 0));
    }
    if (exit_fd_ >= 0) {
        pollfd event{exit_fd_, POLLIN, 0};
        const int timeout = static_cast<int>(std::min(milliseconds, static_cast<unsigned>(INT_MAX)));
        const int result = poll(&event, 1, timeout);
        if (result >= 0 || errno == EINTR) return running();
        close_monitor();
    }
#elif defined(__APPLE__)
    if (!monitor_attempted_) {
        monitor_attempted_ = true;
        {
            const std::lock_guard lock(g_fork_mutex);
            exit_fd_ = kqueue();
            if (exit_fd_ >= 0 && fcntl(exit_fd_, F_SETFD, FD_CLOEXEC) < 0) close_monitor();
        }
        if (exit_fd_ >= 0) {
            struct kevent change{};
            EV_SET(&change, static_cast<uintptr_t>(pid_), EVFILT_PROC, EV_ADD, NOTE_EXIT, 0, nullptr);
            if (kevent(exit_fd_, &change, 1, nullptr, 0, nullptr) < 0) close_monitor();
        }
    }
    if (exit_fd_ >= 0) {
        const timespec timeout{static_cast<time_t>(milliseconds / 1000), static_cast<long>(milliseconds % 1000) * 1'000'000L};
        struct kevent event{};
        const int result = kevent(exit_fd_, nullptr, 0, &event, 1, &timeout);
        if (result == 0 || (result > 0 && !(event.flags & EV_ERROR)) || (result < 0 && errno == EINTR)) return running();
        close_monitor();
    }
#endif
    std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
    return running();
}

unsigned long Process::wait() {
    if (pid_ < 0) return 255;
    if (!done_) {
        int status = 0;
        pid_t r;
        do r = waitpid(pid_, &status, 0);
        while (r < 0 && errno == EINTR);
        done_ = true;
        close_monitor();
        code_ = r == pid_ ? exit_code(status) : 255;
        forget_tool(pid_);
    }
    return code_;
}

void Process::terminate() {
    if (pid_ < 0 || done_) return;
    kill(build_tool_ ? -pid_ : pid_, SIGKILL);
}

std::expected<unsigned long, std::string> run(const Command& command) {
    auto p = Process::start(command);
    if (!p) return std::unexpected(p.error());
    return p->wait();
}

void stop_build_tools() {
    const std::lock_guard lock(g_mutex);
    ++g_stops;
    for (const int pid : g_tools) kill(-pid, SIGKILL);
}

}  // namespace qilin::launcher
