/*
 * sunshineinput 诊断日志 —— 独立于 fcitx5 日志规则的追加式落盘日志。
 *
 * 背景：FCITX_LOGC 的输出受 fcitx5 全局日志规则控制，且随 fcitx5 由 KWin
 * 拉起时只进 journald。2026-11-05 的 accept 错误风暴（5 万余条）把 journal
 * 里的历史记录冲掉，事故无法回溯。这里单独维护一份不经过日志框架的、
 * 带节流的结构化日志，重启 fcitx5 也不会丢。
 *
 * 只记录元数据（字节数、errno、状态、fd 计数），不记录用户输入的文本内容。
 * 文件路径：~/.local/state/sunshine-input/plugin.log（0600，目录 0700）。
 */

#pragma once

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <string>
#include <system_error>

namespace sunshineinput_diag {

// 追加式日志也要有上限：超过 8 MiB 轮转成 .1，最多留两份（16 MiB）。
constexpr off_t kMaxLogBytes = 8LL * 1024 * 1024;
// /proc/self/fd 全目录遍历不必每行都做，每 16 条采样一次。
constexpr uint64_t kFdCountInterval = 16;

class BridgeLog {
public:
    static BridgeLog &instance() {
        static BridgeLog log;
        return log;
    }

    /** 追加一条结构化日志：时间戳、序号、当前进程 fd 数、事件名、键值正文。 */
    void event(const char *name, const char *fmt, ...) {
        if (fd_ < 0) {
            // 轮转后重开失败（fd 耗尽/磁盘满）不能让日志永久静默。
            tryReopen();
            if (fd_ < 0) {
                return;
            }
        }
        char body[1024];
        va_list ap;
        va_start(ap, fmt);
        const int bodyLen = std::vsnprintf(body, sizeof(body), fmt, ap);
        va_end(ap);
        if (bodyLen < 0) {
            return;
        }

        char stamp[48];
        formatTimestamp(stamp, sizeof(stamp));

        char line[1600];
        const int lineLen = std::snprintf(
            line, sizeof(line), "%s seq=%llu fds=%d event=%s %s\n", stamp,
            static_cast<unsigned long long>(++seq_), currentFds(), name, body);
        if (lineLen < 0 || fd_ < 0) {
            return;
        }
        rotateIfNeeded();
        if (fd_ < 0) {
            return;
        }
        const size_t len = std::min(static_cast<size_t>(lineLen), sizeof(line) - 1);
        ssize_t ignored = ::write(fd_, line, len);
        (void)ignored;
    }

    int currentFds() {
        ++eventCount_;
        // 短路写法会让采样失败时 eventCount_ 永不自增，退化成每行都遍历
        // /proc/self/fd；这里固定每 16 条采一次，失败保留上次值。
        if (eventCount_ % kFdCountInterval == 1) {
            const int sampled = countOpenFds();
            if (sampled >= 0) {
                cachedFds_ = sampled;
            }
        }
        return cachedFds_;
    }

    void tryReopen() {
        const auto now = std::chrono::steady_clock::now();
        if (now - lastReopenAttempt_ < std::chrono::seconds(1)) {
            return;
        }
        lastReopenAttempt_ = now;
        fd_ = ::open(path_.c_str(),
                     O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
        if (fd_ >= 0) {
            ::fchmod(fd_, 0600);
        }
    }

    void rotateIfNeeded() {
        struct stat st {};
        if (::fstat(fd_, &st) != 0 || st.st_size < kMaxLogBytes) {
            return;
        }
        ::close(fd_);
        fd_ = -1;
        const std::string backup = path_ + ".1";
        ::rename(path_.c_str(), backup.c_str()); // 覆盖上一份备份
        fd_ = ::open(path_.c_str(),
                     O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
        if (fd_ >= 0) {
            ::fchmod(fd_, 0600);
        } else {
            std::fprintf(stderr,
                         "sunshineinput: diag log reopen failed after rotation: %s\n",
                         path_.c_str());
        }
    }

    const std::string &path() const { return path_; }
    bool valid() const { return fd_ >= 0; }

private:
    BridgeLog() {
        const char *overridePath = ::getenv("SUNSHINE_INPUT_DIAG_LOG");
        if (overridePath && *overridePath) {
            path_ = overridePath;
        } else {
            std::string dir;
            const char *home = ::getenv("HOME");
            if (home && *home) {
                dir = std::string(home) + "/.local/state/sunshine-input";
            } else {
                const char *runtime = ::getenv("XDG_RUNTIME_DIR");
                if (runtime && *runtime) {
                    dir = std::string(runtime) + "/sunshine-input";
                } else {
                    dir = "/tmp/sunshine-input-" + std::to_string(::getuid());
                }
            }
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            if (!ec) {
                ::chmod(dir.c_str(), 0700);
            }
            path_ = dir + "/plugin.log";
        }
        fd_ = ::open(path_.c_str(),
                     O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
        if (fd_ >= 0) {
            ::fchmod(fd_, 0600);
            event("log_open", "path=%s pid=%d", path_.c_str(),
                  static_cast<int>(::getpid()));
        } else {
            // 日志本身打不开时退到 stderr（KWin 拉起的 fcitx5 会进 journal）。
            std::fprintf(stderr,
                         "sunshineinput: cannot open diag log %s: %s\n",
                         path_.c_str(), std::strerror(errno));
        }
    }

    ~BridgeLog() {
        if (fd_ >= 0) {
            event("log_close", "pid=%d", static_cast<int>(::getpid()));
            ::close(fd_);
            fd_ = -1;
        }
    }

    BridgeLog(const BridgeLog &) = delete;
    BridgeLog &operator=(const BridgeLog &) = delete;

    static void formatTimestamp(char *out, size_t size) {
        timespec ts {};
        ::clock_gettime(CLOCK_REALTIME, &ts);
        tm local {};
        ::localtime_r(&ts.tv_sec, &local);
        char base[32];
        std::strftime(base, sizeof(base), "%Y-%m-%dT%H:%M:%S", &local);
        std::snprintf(out, size, "%s.%03ld", base, ts.tv_nsec / 1000000);
    }

    /** 统计 /proc/self/fd 条目，用来直接观察 fd 泄漏是否发生。 */
    static int countOpenFds() {
        DIR *dir = ::opendir("/proc/self/fd");
        if (!dir) {
            return -1;
        }
        int count = 0;
        while (const dirent *entry = ::readdir(dir)) {
            if (entry->d_name[0] != '.') {
                ++count;
            }
        }
        ::closedir(dir);
        return count;
    }

    int fd_ = -1;
    int cachedFds_ = -1;
    std::string path_;
    uint64_t seq_ = 0;
    uint64_t eventCount_ = 0;
    std::chrono::steady_clock::time_point lastReopenAttempt_;
};

} // namespace sunshineinput_diag
