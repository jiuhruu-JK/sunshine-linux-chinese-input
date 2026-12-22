/*
 * sunshine-input-mvp —— fcitx5 原生扩展
 *
 * 目的（MVP）：
 *   让外部程序（sunshine-input-test 客户端、以及后续魔改的 Sunshine）通过
 *   本地 Unix 域套接字提交**一整段 UTF-8 文本**，由扩展在 fcitx5 自身的
 *   事件循环与执行上下文中，取得当前聚焦的 InputContext 并调用公开 API
 *   InputContext::commitString(text) 把文本提交给聚焦应用。
 *
 * 设计要点（逐条对应任务书）：
 *   1. 运行在 fcitx5 进程及其事件循环中（addon + EventLoop::addIOEvent）。
 *   2. 本地 IPC = Unix 域套接字（无需 D-Bus 私有接口）。
 *   3. 只在 fcitx5 执行上下文里处理请求，不跨进程操作 fcitx 内部对象。
 *   4. 提交前校验存在有效且获得焦点的 InputContext；无目标则返回明确错误，
 *      绝不把文本发给旧焦点窗口。
 *   5. 校验 UTF-8 合法性、拒绝空文本、限制消息大小、处理连接中断。
 *   6. 套接字文件权限 0600 + 仅当前用户可访问的目录，防止他人注入文本。
 *   7. 不修改 fcitx5 主体、不使用 Ctrl+Shift+U / 模拟逐字符键盘事件 /
 *      剪贴板粘贴。
 *   8. 常驻存活：连接 fd 由 RAII 回收、资源有上限、故障能自愈、状态可观测
 *      （见 docs/sunshine-cn-input-IMPLEMENTATION.md 3.1 节）。
 */

#include <fcntl.h>
#include <sys/time.h>

#include <fcitx/addonfactory.h>
#include <fcitx/addoninstance.h>
#include <fcitx/addonmanager.h>
#include <fcitx/event.h>
#include <fcitx/inputcontext.h>
#include <fcitx/inputcontextmanager.h>
#include <fcitx/instance.h>
#include <fcitx-utils/event.h>
#include <fcitx-utils/eventloopinterface.h>
#include <fcitx-utils/log.h>

#include "sunshineinput_log.h"

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <exception>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace {

FCITX_DEFINE_LOG_CATEGORY(sunshine_input_log, "sunshineinput");

using DiagLog = sunshineinput_diag::BridgeLog;

// 协议常量：4 字节大端长度前缀 + UTF-8 正文（与 client.cpp 一致）。
constexpr size_t kMaxMessageBytes = 1u << 20; // 1 MiB，防超长消息
constexpr int kMaxPendingClients = 64;        // 并发连接硬上限
constexpr int kListenBacklog = 64;            // listen 队列，避免突发输入排队超时
constexpr uint64_t kHeartbeatIntervalUs = 1000000;   // 1s 心跳
constexpr uint64_t kClientIdleTimeoutUs = 5000000;   // 5s 无进展回收
constexpr uint64_t kClientMaxLifetimeUs = 30000000;  // 30s 绝对存活上限
constexpr int kHeartbeatLogEveryTicks = 30;          // 状态心跳每 30s 一条

// fcitx5 的 IO/Time 回调一旦抛异常，dispatcher 会 FCITX_FATAL / std::abort()，
// 整个输入法进程退出。所有事件回调都必须在边界内吞掉异常并降级。
template <typename F>
bool guarded(const char *where, F &&fn) {
    try {
        return fn();
    } catch (const std::exception &e) {
        // 日志本身也可能抛（内存/磁盘异常），catch 里再抛同样会 abort。
        try {
            sunshineinput_diag::BridgeLog::instance().event(
                "callback_exception", "where=%s what=%s", where, e.what());
        } catch (...) {
        }
        return true;
    } catch (...) {
        try {
            sunshineinput_diag::BridgeLog::instance().event(
                "callback_exception", "where=%s what=unknown", where);
        } catch (...) {
        }
        return true;
    }
}

// 严格校验 UTF-8（拒绝非法字节序列，避免把乱码提交给应用）。
bool isValidUtf8(const std::string &s) {
    size_t i = 0;
    const size_t n = s.size();
    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        size_t extra = 0;
        uint32_t cp = 0;
        if (c < 0x80) {
            i += 1;
            continue;
        } else if ((c & 0xE0) == 0xC0) {
            extra = 1;
            cp = c & 0x1F;
        } else if ((c & 0xF0) == 0xE0) {
            extra = 2;
            cp = c & 0x0F;
        } else if ((c & 0xF8) == 0xF0) {
            extra = 3;
            cp = c & 0x07;
        } else {
            return false; // 续字节或非法首字节
        }
        if (i + extra >= n) {
            return false; // 被截断
        }
        for (size_t k = 1; k <= extra; ++k) {
            const unsigned char cc = static_cast<unsigned char>(s[i + k]);
            if ((cc & 0xC0) != 0x80) {
                return false;
            }
            cp = (cp << 6) | (cc & 0x3F);
        }
        // 拒绝过长编码 / 代理区 / 越界码点
        if ((extra == 1 && cp < 0x80) || (extra == 2 && cp < 0x800) ||
            (extra == 3 && cp < 0x10000) || cp > 0x10FFFF ||
            (cp >= 0xD800 && cp <= 0xDFFF)) {
            return false;
        }
        i += extra + 1;
    }
    return true;
}

// 探测 path 上的 socket 是否已无活跃监听者。
// 返回 true = 明确没有活跃实例（只有 ENOENT / ECONNREFUSED），可以安全重建；
// 返回 false = 有实例正在监听，或探测不了、结果不确定，绝不能 unlink 抢注。
// 背景：fcitx5 中途重启时，旧实例析构里的 unlink 会删掉新实例刚建好的
// socket（2026-10-13 宿主机实际踩坑），导致 socket 变成孤儿、客户端
// connect 报 ENOENT。两处防范：bind 前探测、析构按 inode 认领。
bool probeSocketDead(const std::string &path) {
    // 必须用非阻塞 fd：监听队列满时阻塞 connect 会挂起 fcitx5 事件循环，
    // 而且这个函数会在心跳回调里被调用。
    const int fd = ::socket(AF_UNIX,
                            SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        // 无法探测（EMFILE/ENOMEM 等，正是事故场景）时必须保守判「可能有
        // 监听者」。判成死会让 tryBind 去 unlink 掉别人正在用的 socket，
        // bind 一个新路径根本不会报「对方还活着」的错，注释里的旧假设不成立。
        return false;
    }
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        ::close(fd);
        return false; // 同样按「可能有监听者」保守处理
    }
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
    const int rc =
        ::connect(fd, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr));
    const int err = errno;
    ::close(fd);
    if (rc == 0) {
        return false; // 有活跃监听者
    }
    // 非阻塞 connect 在队列满/连接建立中也会返回这些 errno，同样说明
    // 有监听者，绝不能当成死 socket 去 unlink 抢注。
    if (err == EINPROGRESS || err == EAGAIN || err == EWOULDBLOCK ||
        err == EALREADY || err == EISCONN) {
        return false;
    }
    return err == ENOENT || err == ECONNREFUSED;
}

// 每个接入的客户端连接：累计读满 4 字节长度头，再读正文。
//
// 2026-11-05 事故根因：这里原来只是裸 int fd，dropClient() 只从 map 里
// erase，没有任何路径 close(fd)。一段文本 = 一条新连接 = 泄漏一个 fd，
// 攒满 fcitx5 的 1024 个名额后 accept4() 永久报 EMFILE，监听队列堵死，
// 插件再也不工作，只有重启 fcitx5 才能恢复。
// 现在 fd 的所有权归 ClientConn：无论从哪条路径离开 map，析构都会归还 fd。
struct ClientConn {
    int fd = -1;
    uint64_t seq = 0;                        // 诊断日志关联序号
    const char *dropReason = "unspecified";  // 诊断日志：释放原因
    uint64_t createdUs = 0;                  // 绝对存活上限用
    uint64_t lastActivityUs = 0;             // 心跳回收半开连接用
    unsigned char hdr[4] = {0, 0, 0, 0};    // 长度头可分片到达
    size_t headerGot = 0;
    bool committed = false;  // 本帧已交给 commitString，绝不允许二次上屏
    bool headerRead = false;
    size_t want = 0;
    size_t got = 0;
    std::vector<char> buf;

    ClientConn() = default;
    ClientConn(const ClientConn &) = delete;
    ClientConn &operator=(const ClientConn &) = delete;

    ~ClientConn() {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }
};

// 一条连接的所有资源放在同一个 map 节点里，一次插入、一次 erase。
// 声明顺序保证析构时先注销事件源、再由 ClientConn 关闭 fd；也避免
// 「conn 已入 map、事件源插入抛异常」造成有连接没事件源的窗口。
struct ClientSlot {
    std::unique_ptr<ClientConn> conn;
    std::unique_ptr<fcitx::EventSourceIO> ev;
};

} // namespace

class SunshineInputAddon : public fcitx::AddonInstance {
public:
    explicit SunshineInputAddon(fcitx::AddonManager *manager)
        : instance_(manager->instance()), manager_(manager) {
        // 预留一个 fd（/dev/null）。fd 耗尽时先释放它，才能 accept 并排空
        // 积压连接，避免监听队列永久堵死（经典 accept EMFILE 处理）。
        reserveFd_ = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        // addon 构造也在 fcitx5 主线程上，异常不能穿透到 addon loader。
        try {
            setupSocket();
        } catch (const std::exception &e) {
            DiagLog::instance().event("ctor_exception",
                                      "where=setupSocket what=%s", e.what());
            passive_ = true;
        } catch (...) {
            DiagLog::instance().event("ctor_exception",
                                      "where=setupSocket what=unknown");
            passive_ = true;
        }
        try {
            setupHeartbeat();
        } catch (...) {
            // 构造期异常绝不能穿透到 fcitx5 的 addon loader（会 abort）。
            std::fprintf(stderr, "sunshineinput: heartbeat setup failed\n");
        }
    }

    ~SunshineInputAddon() override {
        try {
            DiagLog::instance().event("shutdown", "clients=%zu path=%s",
                                      clients_.size(), socketPath_.c_str());
            heartbeat_.reset();
            heartbeatRetry_.reset();
            clients_.clear(); // 每个 ClientSlot 先注销事件源再关 fd
            releaseListener();
            if (reserveFd_ >= 0) {
                ::close(reserveFd_);
                reserveFd_ = -1;
            }
        } catch (...) {
            // 析构默认 noexcept，异常逃出去就是 std::terminate()。
        }
    }

    void reloadConfig() override {}
    void save() override {}

private:
    // 释放监听资源并把 inode 认领清零。任何「放弃监听」的路径都必须走这里：
    // 否则 boundInode_ 残留旧值，tmpfs 上 inode 号复用时 tryBind 会误删
    // 别的活跃实例的 socket 文件。
    void releaseListener() {
        listenEvent_.reset();
        if (listenFd_ >= 0) {
            ::close(listenFd_);
            listenFd_ = -1;
        }
        if (!socketPath_.empty() && boundInode_ != 0) {
            struct stat st {};
            if (::stat(socketPath_.c_str(), &st) == 0 &&
                st.st_ino == boundInode_) {
                ::unlink(socketPath_.c_str());
            }
        }
        boundInode_ = 0;
    }
    // ---------- 套接字生命周期 ----------
    void setupSocket() {
        DiagLog::instance().event("setup_begin", "pid=%d log=%s",
                                  static_cast<int>(::getpid()),
                                  DiagLog::instance().path().c_str());
        const char *runtimeDir = ::getenv("XDG_RUNTIME_DIR");
        if (runtimeDir && *runtimeDir) {
            socketDir_ = std::string(runtimeDir) + "/sunshine-input";
        } else {
            socketDir_ = "/tmp/sunshine-input-" + std::to_string(::getuid());
        }
        socketPath_ = socketDir_ + "/sunshine-input.sock";

        // 目录建不起来也要进 passive，交给心跳重试，不能静默永久失效。
        if (!ensureSocketDir()) {
            DiagLog::instance().event("passive", "reason=dir_unavailable dir=%s",
                                      socketDir_.c_str());
            passive_ = true;
            return;
        }

        // 构造期绝不 sleep / 绝不循环重试。旧版 150×200ms=30s 的同步等待
        // 会把 fcitx5 整个事件循环冻住 30 秒（旧实例退场慢是常态）。
        // 现在只做一次探测：有活跃实例就进 passive，心跳每秒尝试接管，
        // 恢复延迟 <=1s，事件循环全程可用，也绝不 unlink 别人正在用的 socket。
        if (!probeSocketDead(socketPath_)) {
            DiagLog::instance().event("takeover_wait", "reason=live_instance");
            FCITX_LOGC(sunshine_input_log, Info)
                << "sunshine-input defers takeover of " << socketPath_
                << " to the heartbeat";
            passive_ = true;
            return;
        }
        if (!tryBind()) {
            DiagLog::instance().event("bind_pending", "path=%s",
                                      socketPath_.c_str());
            FCITX_LOGC(sunshine_input_log, Warn)
                << "cannot take over " << socketPath_
                << ", extension stays passive and retries via heartbeat";
            passive_ = true;
            return;
        }

        if (!registerListenEvent()) {
            // 关键：tryBind 已成功但事件源没注册上时，必须把监听彻底释放，
            // 否则心跳里的 probeSocketDead 会连到「自己」并永远判成
            // live_instance，插件永久 passive 且不自愈。
            releaseListener();
            return;
        }
        passive_ = false;
        FCITX_LOGC(sunshine_input_log, Info)
            << "sunshine-input listening on " << socketPath_;
        DiagLog::instance().event(
            "listening", "path=%s fd=%d inode=%llu backlog=%d max_clients=%d",
            socketPath_.c_str(), listenFd_,
            static_cast<unsigned long long>(boundInode_), kListenBacklog,
            kMaxPendingClients);
    }

    bool ensureSocketDir() {
        // 这个函数会被心跳每秒调用，失败日志交给 recoverEvent() 统一节流，
        // 这里不再直写 FCITX 日志，避免持续失败时每秒刷一条 Error。
        if (::mkdir(socketDir_.c_str(), 0700) != 0 && errno != EEXIST) {
            return false;
        }
        // EEXIST 时也要确认真的是目录，同名普通文件会让 bind 永远 ENOTDIR。
        struct stat st {};
        return ::stat(socketDir_.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
    }

    bool registerListenEvent() {
        try {
            listenEvent_ = instance_->eventLoop().addIOEvent(
                listenFd_, fcitx::IOEventFlag::In,
                [this](fcitx::EventSourceIO *, int, fcitx::IOEventFlags) {
                    return guarded("onAccept", [this] { return onAccept(); });
                });
            if (!listenEvent_) {
                DiagLog::instance().event("event_source_exception",
                                          "where=listen what=null_source");
                releaseListener();
                passive_ = true;
                return false;
            }
            return true;
        } catch (const std::exception &e) {
            DiagLog::instance().event("event_source_exception",
                                      "where=listen what=%s", e.what());
            releaseListener();
            passive_ = true;
            return false;
        } catch (...) {
            DiagLog::instance().event("event_source_exception",
                                      "where=listen what=unknown");
            releaseListener();
            passive_ = true;
            return false;
        }
    }

    // ---------- 常驻心跳：回收、自愈、可观测 ----------
    // fcitx5 官方周期定时器的用法：回调返回 true 保持事件源，
    // 用 setNextInterval() + setOneShot() 安排下一次 tick，时钟 CLOCK_MONOTONIC。
    // 见 src/lib/fcitx/instance.cpp 的 periodicalSave_。
    void setupHeartbeat(bool force = false) {
        if (!force && heartbeat_) {
            return;
        }
        heartbeat_.reset(); // 回调内销毁当前 time source 是 fcitx5 支持的模式
        // 注册失败时立即再试一次（无 sleep），失败也不让异常穿透构造。
        for (int attempt = 0; attempt < 2 && !heartbeat_; ++attempt) {
            try {
                heartbeat_ = instance_->eventLoop().addTimeEvent(
                    CLOCK_MONOTONIC,
                    fcitx::now(CLOCK_MONOTONIC) + kHeartbeatIntervalUs, 0,
                    [this](fcitx::EventSourceTime *time, uint64_t) {
                        // 整个 tick 再包一层：reschedule 的日志、定时器重建
                        // 里的任何异常都必须被吞掉，否则 dispatcher 会 abort。
                        return guarded("heartbeat_tick", [this, time] {
                            guarded("onHeartbeat", [this] {
                                onHeartbeat();
                                return true;
                            });
                            bool rescheduled = false;
                            try {
                                time->setNextInterval(kHeartbeatIntervalUs);
                                time->setOneShot();
                                rescheduled = true;
                            } catch (...) {
                            }
                            if (!rescheduled) {
                                // oneshot 源重排失败后处于 Disabled，强制重建
                                // 必须排在日志之前：日志一抛异常被外层吞掉，
                                // 就会跳过重建、心跳停摆。
                                setupHeartbeat(true);
                                try {
                                    DiagLog::instance().event(
                                        "event_source_exception",
                                        "where=heartbeat_reschedule what=unknown");
                                } catch (...) {
                                }
                            }
                            return true;
                        });
                    });
            } catch (const std::exception &e) {
                try {
                    DiagLog::instance().event("event_source_exception",
                                              "where=heartbeat_setup what=%s",
                                              e.what());
                } catch (...) {
                }
            } catch (...) {
            }
        }
        if (heartbeat_) {
            heartbeatRetryCount_ = 0;
            return;
        }
        // 两次注册都失败时，心跳是单点，没有它 passive 就永不恢复。
        // 用 defer 事件在后续事件循环里有界重试（上限 8 轮，不会空转死循环）。
        if (heartbeatRetryCount_ < 8 && !heartbeatRetry_) {
            ++heartbeatRetryCount_;
            try {
                heartbeatRetry_ = instance_->eventLoop().addDeferEvent(
                    [this](fcitx::EventSource *) {
                        heartbeatRetry_.reset(); // 回到可重新注册的状态
                        setupHeartbeat(true);
                        return false; // 一次性，由 dispatcher 移除
                    });
            } catch (...) {
            }
        } else if (!heartbeatRetry_) {
            try {
                DiagLog::instance().event(
                    "heartbeat_unavailable",
                    "reason=add_time_event_failed attempts=%llu",
                    static_cast<unsigned long long>(heartbeatRetryCount_));
            } catch (...) {
            }
        }
    }

    void onHeartbeat() {
        ++heartbeatTicks_;
        const uint64_t nowUs = fcitx::now(CLOCK_MONOTONIC);

        // 1) 回收半开连接。除了「5 秒无进展」，还要有 30 秒绝对上限：
        // 慢速对端只要每 <5s 发 1 字节就能绕过 idle 判定长期占住槽位。
        std::vector<ClientConn *> stale;
        for (auto &entry : clients_) {
            ClientConn *raw = entry.first;
            const bool idle = nowUs > raw->lastActivityUs &&
                              nowUs - raw->lastActivityUs > kClientIdleTimeoutUs;
            const bool tooOld = nowUs > raw->createdUs &&
                                nowUs - raw->createdUs > kClientMaxLifetimeUs;
            if (idle || tooOld) {
                stale.push_back(raw);
            }
        }
        for (ClientConn *raw : stale) {
            raw->dropReason = "idle_timeout";
            dropClient(raw);
        }
        if (!stale.empty()) {
            DiagLog::instance().event("idle_reaped", "count=%zu", stale.size());
        }

        // 2) 监听健康检查与自愈。
        checkListener();

        // 3) 每 30 秒一条状态心跳，随时能确认插件还活着、fd 有没有涨。
        if (heartbeatTicks_ % kHeartbeatLogEveryTicks == 0) {
            DiagLog::instance().event(
                "heartbeat",
                "ticks=%llu clients=%zu listen_fd=%d passive=%d "
                "accepted=%llu committed=%llu rejected=%llu drained=%llu",
                static_cast<unsigned long long>(heartbeatTicks_),
                clients_.size(), listenFd_, static_cast<int>(passive_),
                static_cast<unsigned long long>(acceptedTotal_),
                static_cast<unsigned long long>(committedTotal_),
                static_cast<unsigned long long>(rejectedTotal_),
                static_cast<unsigned long long>(drainedTotal_));
        }
    }

    void checkListener() {
        if (socketPath_.empty()) {
            return;
        }
        if (passive_) {
            // 每秒尝试一次恢复，延迟 <=1s；不 sleep、不阻塞事件循环。
            recoverSocket();
            return;
        }
        // 监听 fd 是否还有效。
        if (listenFd_ < 0 || ::fcntl(listenFd_, F_GETFD) < 0) {
            DiagLog::instance().event("listener_lost", "reason=bad_fd");
            // 监听已坏，必须先释放，不能让 recoverSocket 的复用分支把它
            // 当成完好的监听又置回 active。
            releaseListener();
            passive_ = true;
            recoverSocket();
            return;
        }
        // 自己建的 socket 文件是否还在（被误删会让客户端 connect 永久 ENOENT）。
        struct stat st {};
        if (::stat(socketPath_.c_str(), &st) != 0) {
            const int err = errno;
            DiagLog::instance().event("listener_lost",
                                      "reason=socket_file_missing errno=%d", err);
            // 文件已不在，listenFd 绑的是已 unlink 的 inode，继续复用
            // 会「看似在线但永远收不到连接」。必须重建。
            releaseListener();
            passive_ = true;
            recoverSocket();
            return;
        }
        if (boundInode_ != 0 && st.st_ino != boundInode_) {
            // 别人的 socket（重启竞争中的新实例）。旧实现只记日志，结果
            // 自己的 listen fd 永远有效却永远收不到连接 = 静默失效。
            // 现在主动让出：不 unlink 不抢注，释放监听后由心跳等对方退场接管。
            DiagLog::instance().event("listener_yield", "inode=%llu expected=%llu",
                                      static_cast<unsigned long long>(st.st_ino),
                                      static_cast<unsigned long long>(boundInode_));
            // 走统一的释放路径，把 boundInode_ 一并清零。
            releaseListener();
            passive_ = true;
        }
    }

    // 恢复过程中的失败每秒最多一条日志，避免 passive 期间刷屏。
    void recoverEvent(const char *reason) {
        const auto now = std::chrono::steady_clock::now();
        if (now - lastRecoverLog_ < std::chrono::seconds(1)) {
            ++suppressedRecovers_;
            return;
        }
        DiagLog::instance().event(
            "recover", "reason=%s suppressed=%llu path=%s", reason,
            static_cast<unsigned long long>(suppressedRecovers_),
            socketPath_.c_str());
        lastRecoverLog_ = now;
        suppressedRecovers_ = 0;
    }

    // 轻量重建：只尝试一次，不 sleep、不阻塞事件循环、不抢活跃实例。
    void recoverSocket() {
        if (socketPath_.empty()) {
            return;
        }
        if (!ensureSocketDir()) {
            recoverEvent("dir_unavailable");
            return;
        }
        // 状态一致化：passive 标记下若还握着监听，说明只是标记错了
        // （例如构造末尾记日志抛异常）。直接复用，绝不无条件拆掉一套
        // 可用的监听 —— 拆了又没建回来就是「看似在线实则失效」。
        if (listenFd_ >= 0) {
            // 复用前必须确认这套监听真的可用：fd 有效、socket 文件还在、
            // 且 inode 仍是自己 bind 的那个。否则 release 后走重建路径。
            struct stat st {};
            const bool usable =
                ::fcntl(listenFd_, F_GETFD) >= 0 &&
                ::stat(socketPath_.c_str(), &st) == 0 && boundInode_ != 0 &&
                st.st_ino == boundInode_;
            if (usable) {
                if (!listenEvent_ && !registerListenEvent()) {
                    recoverEvent("event_source_failed");
                    return;
                }
                passive_ = false;
                DiagLog::instance().event("recovered",
                                          "reason=reuse_listener fd=%d",
                                          listenFd_);
                return;
            }
            DiagLog::instance().event("recover_rebuild",
                                      "reason=stale_listener fd=%d", listenFd_);
            releaseListener();
        }

        // 没有自己的监听时才判活。probeSocketDead 现在对「无法探测 /
        // 结果不确定」一律返回 false，只有明确 ENOENT/ECONNREFUSED 才动手，
        // 不会在 fd 压力下误删别的活跃实例的 socket。
        if (!probeSocketDead(socketPath_)) {
            recoverEvent("not_dead");
            return;
        }
        releaseListener(); // 清残留 inode 状态，此时文件已不存在或是孤儿
        if (!tryBind()) {
            recoverEvent("bind_failed");
            passive_ = true;
            return;
        }
        if (!registerListenEvent()) {
            recoverEvent("event_source_failed");
            return;
        }
        passive_ = false;
        FCITX_LOGC(sunshine_input_log, Info)
            << "sunshine-input recovered listening on " << socketPath_;
        DiagLog::instance().event("recovered", "path=%s fd=%d inode=%llu",
                                  socketPath_.c_str(), listenFd_,
                                  static_cast<unsigned long long>(boundInode_));
    }

    // fd 耗尽时的兜底：释放预留 fd，把积压在 listen 队列里的连接全部
    // accept 后立刻关闭，让队列保持可排空，避免 Sunshine 侧 connect 卡满超时。
    void drainOnFdExhaustion(int err) {
        if (reserveFd_ >= 0) {
            ::close(reserveFd_);
            reserveFd_ = -1;
        } else if (!clients_.empty()) {
            // 预留 fd 没拿到（open 失败 / 上次重开失败）时，牺牲最久没动静
            // 的那条连接腾出名额，保证队列仍能被排空，不退回永久堵死状态。
            ClientConn *victim = nullptr;
            uint64_t oldest = UINT64_MAX;
            for (auto &entry : clients_) {
                ClientConn *raw = entry.first;
                if (raw->lastActivityUs < oldest) {
                    oldest = raw->lastActivityUs;
                    victim = raw;
                }
            }
            if (victim) {
                victim->dropReason = "fd_pressure_victim";
                dropClient(victim);
            }
        }
        int drained = 0;
        const int limit = kListenBacklog + kMaxPendingClients;
        while (drained < limit) {
            const int fd = ::accept4(listenFd_, nullptr, nullptr,
                                     SOCK_CLOEXEC | SOCK_NONBLOCK);
            if (fd < 0) {
                break;
            }
            ::close(fd); // 无回执，主机按 rejected 处理，不会注入乱码字节
            ++drained;
        }
        drainedTotal_ += static_cast<uint64_t>(drained);
        reserveFd_ = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        // 一次 EMFILE 会触发大量 accept 失败，日志同样按秒节流。
        const auto now = std::chrono::steady_clock::now();
        if (now - lastDrainLog_ < std::chrono::seconds(1)) {
            ++suppressedDrains_;
        } else {
            DiagLog::instance().event(
                "fd_exhaustion",
                "errno=%d (%s) drained=%d clients=%zu reserve_fd=%d "
                "drained_total=%llu suppressed=%llu",
                err, ::strerror(err), drained, clients_.size(), reserveFd_,
                static_cast<unsigned long long>(drainedTotal_),
                static_cast<unsigned long long>(suppressedDrains_));
            lastDrainLog_ = now;
            suppressedDrains_ = 0;
        }
    }

    // bind 相关失败会被心跳每秒重试，错误日志统一按秒节流，避免刷 journal。
    void bindError(const char *stage, int err) {
        const auto now = std::chrono::steady_clock::now();
        if (now - lastBindErrorLog_ < std::chrono::seconds(1)) {
            ++suppressedBindErrors_;
            return;
        }
        FCITX_LOGC(sunshine_input_log, Error)
            << "bind " << stage << " failed: "
            << (err ? ::strerror(err) : "invalid socket path");
        DiagLog::instance().event(
            "bind_error", "stage=%s errno=%d (%s) suppressed=%llu path=%s",
            stage, err, err ? ::strerror(err) : "invalid socket path",
            static_cast<unsigned long long>(suppressedBindErrors_),
            socketPath_.c_str());
        lastBindErrorLog_ = now;
        suppressedBindErrors_ = 0;
    }

    // 一次 bind 尝试：成功返回 true；失败时清理 fd 并返回 false。
    bool tryBind() {
        // 绝不 unlink 别人正在监听的 socket。只有文件不存在、是自己上次
        // 建的、或确认已无监听者的孤儿，才允许清理后重建。
        struct stat existing {};
        if (::lstat(socketPath_.c_str(), &existing) == 0 &&
            !probeSocketDead(socketPath_)) {
            // 只要文件存在且有活跃监听者就绝不 unlink。这里不能用「历史
            // inode 相等」短路：tmpfs 上 inode 号会回收复用，旧值相等也
            // 可能指向别的活跃实例，误删会让对方静默失效。
            DiagLog::instance().event(
                "bind_skip", "reason=live_socket inode=%llu",
                static_cast<unsigned long long>(existing.st_ino));
            return false;
        }
        ::unlink(socketPath_.c_str());
        listenFd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK,
                             0);
        if (listenFd_ < 0) {
            bindError("socket", errno);
            return false;
        }
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        if (socketPath_.size() >= sizeof(addr.sun_path)) {
            bindError("path_too_long", 0);
            ::close(listenFd_);
            listenFd_ = -1;
            return false;
        }
        std::strncpy(addr.sun_path, socketPath_.c_str(), sizeof(addr.sun_path) - 1);
        if (::bind(listenFd_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) !=
            0) {
            bindError("bind", errno);
            ::close(listenFd_);
            listenFd_ = -1;
            return false;
        }
        ::chmod(socketPath_.c_str(), 0600); // 仅属主可读写
        if (::listen(listenFd_, kListenBacklog) != 0) {
            bindError("listen", errno);
            ::close(listenFd_);
            listenFd_ = -1;
            return false;
        }
        // 记下自己建的 socket 文件 inode：析构时只认这个 inode，
        // 防止误删重启竞争中新实例重建的同名 socket。
        struct stat st {};
        if (::stat(socketPath_.c_str(), &st) != 0) {
            // 拿不到 inode 会让 inode 认领与 yield 防御整体失效，出现
            // 「看似在线但收不到连接且不自愈」。当作本次 bind 失败，
            // 下一轮心跳再建；不 unlink，避免在竞争里误删别人的文件。
            bindError("stat", errno);
            ::close(listenFd_);
            listenFd_ = -1;
            boundInode_ = 0;
            return false;
        }
        boundInode_ = st.st_ino;
        DiagLog::instance().event("bound", "fd=%d inode=%llu path=%s",
                                  listenFd_,
                                  static_cast<unsigned long long>(boundInode_),
                                  socketPath_.c_str());
        return true;
    }

    bool onAccept() {
        while (true) {
            const int fd = ::accept4(listenFd_, nullptr, nullptr,
                                     SOCK_CLOEXEC | SOCK_NONBLOCK);
            if (fd < 0) {
                const int acceptErrno = errno;
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    return true; // 已排空
                }
                if (acceptErrno == EMFILE || acceptErrno == ENFILE) {
                    drainOnFdExhaustion(acceptErrno);
                }
                // FCITX 日志和诊断日志一起按秒节流。2026-11-05 事故里
                // 51424 条 accept 错误把 journal 冲掉、CPU 和磁盘打满，
                // 现在同类错误每秒最多一条，其余计入 suppressed。
                const auto now = std::chrono::steady_clock::now();
                const bool sameBurst =
                    acceptErrno == lastAcceptErrno_ &&
                    now - lastAcceptErrorLog_ < std::chrono::seconds(1);
                if (sameBurst) {
                    ++suppressedAcceptErrors_;
                } else {
                    FCITX_LOGC(sunshine_input_log, Error)
                        << "accept failed: " << ::strerror(acceptErrno);
                    DiagLog::instance().event(
                        "accept_error",
                        "errno=%d (%s) suppressed=%llu clients=%zu",
                        acceptErrno, ::strerror(acceptErrno),
                        static_cast<unsigned long long>(suppressedAcceptErrors_),
                        clients_.size());
                    suppressedAcceptErrors_ = 0;
                    lastAcceptErrno_ = acceptErrno;
                    lastAcceptErrorLog_ = now;
                }
                return true; // 监听套接字仍有效，继续
            }
            if (clients_.size() >= kMaxPendingClients) {
                // 洪峰时每条连接一条 Warn 会重现日志风暴，按秒合并。
                const auto now = std::chrono::steady_clock::now();
                if (now - lastClientLimitLog_ < std::chrono::seconds(1)) {
                    ++suppressedClientLimits_;
                } else {
                    FCITX_LOGC(sunshine_input_log, Warn)
                        << "too many clients, drop";
                    DiagLog::instance().event(
                        "client_limit",
                        "fd=%d clients=%zu max=%d suppressed=%llu", fd,
                        clients_.size(), kMaxPendingClients,
                        static_cast<unsigned long long>(suppressedClientLimits_));
                    suppressedClientLimits_ = 0;
                    lastClientLimitLog_ = now;
                }
                ::close(fd);
                continue;
            }
            // fd 一拿到手就交给 RAII 守卫：后面任何分配抛异常都不会漏掉它。
            struct FdGuard {
                int fd;
                ~FdGuard() {
                    if (fd >= 0) {
                        ::close(fd);
                    }
                }
            } guard {fd};

            std::unique_ptr<ClientConn> conn;
            std::unique_ptr<fcitx::EventSourceIO> ev;
            try {
                conn = std::make_unique<ClientConn>();
                conn->fd = fd;
                guard.fd = -1; // 所有权移交给 ClientConn
                conn->seq = ++seqCounter_;
                const uint64_t nowUs = fcitx::now(CLOCK_MONOTONIC);
                conn->createdUs = nowUs;
                conn->lastActivityUs = nowUs;
                ++acceptedTotal_;
                ClientConn *raw = conn.get();
                DiagLog::instance().event("accept", "seq=%llu fd=%d clients=%zu",
                                          static_cast<unsigned long long>(raw->seq),
                                          fd, clients_.size());
                ev = instance_->eventLoop().addIOEvent(
                    fd,
                    fcitx::IOEventFlags {fcitx::IOEventFlag::In,
                                         fcitx::IOEventFlag::Hup},
                    [this, raw](fcitx::EventSourceIO *, int,
                                fcitx::IOEventFlags) {
                        return guarded("onReadable", [this, raw] {
                            return onReadable(raw);
                        });
                    });
                // conn 与事件源放进同一个节点，一次插入、一次 erase。
                // 局部变量析构顺序是 ev 先注销事件源、conn 再关 fd。
                ClientSlot slot;
                slot.conn = std::move(conn);
                slot.ev = std::move(ev);
                clients_[raw] = std::move(slot);
            } catch (const std::exception &e) {
                DiagLog::instance().event("event_source_exception",
                                          "where=client what=%s", e.what());
                continue;
            } catch (...) {
                DiagLog::instance().event("event_source_exception",
                                          "where=client what=unknown");
                continue;
            }
        }
    }

    void dropClient(ClientConn *raw) {
        // 先释放再记日志：日志抛异常（被 guarded 吞掉）时连接也不能留在
        // map 里，否则下一轮 onReadable 会把同一段文本重复上屏。
        const uint64_t seq = raw->seq;
        const int fd = raw->fd;
        const char *reason = raw->dropReason;
        const size_t count = clients_.size();
        clients_.erase(raw); // ClientSlot 析构：先注销事件源，再关 fd
        try {
            DiagLog::instance().event(
                "drop", "seq=%llu fd=%d reason=%s clients=%zu",
                static_cast<unsigned long long>(seq), fd, reason, count);
        } catch (...) {
        }
    }

    bool onReadable(ClientConn *c) {
        if (c->committed) {
            // 上一轮提交后日志/回执抛异常被 guarded 吞掉、连接没摘除：
            // 这里直接丢弃，绝不能再次 commitString 让整段文本重复上屏。
            c->dropReason = "duplicate_guard";
            dropClient(c);
            return true;
        }
        c->lastActivityUs = fcitx::now(CLOCK_MONOTONIC);

        // 读长度头：客户端 fd 是 O_NONBLOCK，旧代码在这里用 MSG_WAITALL，
        // 一旦 4 字节分片到达就返回 1..3，被当成坏帧直接丢连接，文本丢失。
        // 改成按字节累计，没读满就等下一次可读，不影响整段提交语义。
        if (!c->headerRead) {
            while (c->headerGot < sizeof(c->hdr)) {
                const ssize_t n = ::recv(c->fd, c->hdr + c->headerGot,
                                         sizeof(c->hdr) - c->headerGot, 0);
                if (n == 0) {
                    c->dropReason = "header_peer_closed";
                    dropClient(c); // 对端关闭
                    return true;
                }
                if (n < 0) {
                    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                        return true; // 等下一次可读，保留已读到的头字节
                    }
                    c->dropReason = "header_recv_error";
                    dropClient(c);
                    return true;
                }
                c->headerGot += static_cast<size_t>(n);
            }
            const uint32_t len = (static_cast<uint32_t>(c->hdr[0]) << 24) |
                                 (static_cast<uint32_t>(c->hdr[1]) << 16) |
                                 (static_cast<uint32_t>(c->hdr[2]) << 8) |
                                 static_cast<uint32_t>(c->hdr[3]);
            if (len == 0 || len > kMaxMessageBytes) {
                FCITX_LOGC(sunshine_input_log, Warn)
                    << "bad length " << len << ", drop";
                DiagLog::instance().event("bad_length", "seq=%llu len=%u max=%zu",
                                          static_cast<unsigned long long>(c->seq),
                                          len, kMaxMessageBytes);
                c->dropReason = "bad_length";
                // 协议层面明确的坏帧给一个 'E' 回执，别让主机靠 EOF 猜，
                // 也避免 close 时未读数据触发 RST。
                reply(c->fd, false);
                dropClient(c);
                return true;
            }
            c->headerRead = true;
            c->want = len;
            c->buf.resize(len);
            DiagLog::instance().event("frame", "seq=%llu bytes=%zu",
                                      static_cast<unsigned long long>(c->seq),
                                      c->want);
        }

        // 读正文
        while (c->got < c->want) {
            const ssize_t n =
                ::recv(c->fd, c->buf.data() + c->got, c->want - c->got, 0);
            if (n == 0) {
                c->dropReason = "body_peer_closed";
                dropClient(c);
                return true;
            }
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                    return true; // 等下一次可读
                }
                c->dropReason = "body_recv_error";
                dropClient(c);
                return true;
            }
            c->got += static_cast<size_t>(n);
        }

        const std::string text(c->buf.data(), c->buf.size());
        currentSeq_ = c->seq;
        // 先立标记：即便 commitToFocused 内部（含 commitString 之后的日志）
        // 抛异常被吞，连接也只会被 duplicate_guard 丢弃，不会二次上屏。
        c->committed = true;
        const bool ok = commitToFocused(text);
        // 提交之后的统计/日志/回执都可能抛，包起来保证 dropClient 必执行。
        try {
            if (ok) {
                ++committedTotal_;
            } else {
                ++rejectedTotal_;
            }
            DiagLog::instance().event(
                "commit_result", "seq=%llu ok=%d bytes=%zu",
                static_cast<unsigned long long>(c->seq),
                static_cast<int>(ok), text.size());
            reply(c->fd, ok);
        } catch (...) {
        }
        c->dropReason = "completed";
        dropClient(c);
        return true;
    }

    // ---------- 核心：把整段文本提交给当前聚焦应用 ----------
    bool commitToFocused(const std::string &text) {
        if (text.empty()) {
            FCITX_LOGC(sunshine_input_log, Warn) << "empty text rejected";
            DiagLog::instance().event("reject", "seq=%llu reason=empty bytes=0",
                                      static_cast<unsigned long long>(currentSeq_));
            return false;
        }
        if (!isValidUtf8(text)) {
            FCITX_LOGC(sunshine_input_log, Warn) << "invalid utf-8 rejected";
            DiagLog::instance().event("reject",
                                      "seq=%llu reason=invalid_utf8 bytes=%zu",
                                      static_cast<unsigned long long>(currentSeq_),
                                      text.size());
            return false;
        }
        fcitx::InputContextManager &icm = instance_->inputContextManager();
        fcitx::InputContext *ic = icm.mostRecentInputContext();
        DiagLog::instance().event(
            "focus_check", "seq=%llu has_ic=%d has_focus=%d bytes=%zu",
            static_cast<unsigned long long>(currentSeq_),
            static_cast<int>(ic != nullptr),
            static_cast<int>(ic != nullptr && ic->hasFocus()), text.size());
        if (!ic || !ic->hasFocus()) {
            FCITX_LOGC(sunshine_input_log, Warn)
                << "no focused input context, refuse to inject";
            DiagLog::instance().event("reject",
                                      "seq=%llu reason=no_focus bytes=%zu",
                                      static_cast<unsigned long long>(currentSeq_),
                                      text.size());
            return false; // 不发给旧焦点窗口
        }
        // 同焦点增量去重：手机语音输入把「整段累积文本」整段发来，
        // 原样提交会滚雪球。新文本以上次提交内容为前缀时只提交新增后缀；
        // 与上次完全相同（纯重发）则无需再提交。不同 IC（换了窗口/应用）
        // 一律整段提交，不做去重，避免跨应用串扰。
        std::string toCommit = text;
        if (ic->uuid() == lastCommitIcUuid_ &&
            text.size() >= lastCommittedText_.size() &&
            text.compare(0, lastCommittedText_.size(), lastCommittedText_) == 0) {
            toCommit = text.substr(lastCommittedText_.size());
        }
        if (toCommit.empty()) {
            // 整段与上次提交内容一致：文字已在窗口里，不重复上屏。
            lastCommitIcUuid_ = ic->uuid();
            lastCommittedText_ = text;
            FCITX_LOGC(sunshine_input_log, Info)
                << "duplicate full resend, nothing to commit (seq="
                << currentSeq_ << ")";
            return true;
        }
        ic->commitString(toCommit); // 公开 API，走标准文字提交路径
        lastCommitIcUuid_ = ic->uuid();
        lastCommittedText_ = text;
        try {
            FCITX_LOGC(sunshine_input_log, Info)
                << "committed " << text.size() << " bytes to focused IC";
            DiagLog::instance().event("commit", "seq=%llu bytes=%zu result=K",
                                      static_cast<unsigned long long>(currentSeq_),
                                      text.size());
        } catch (...) {
            // 上屏已完成，日志异常不能改变返回值；c->committed 已置位，
            // 连接无论如何都不会二次提交。
        }
        return true;
    }

    static void reply(int fd, bool ok) {
        const char status = ok ? 'K' : 'E';
        // fd 是 O_NONBLOCK，旧代码忽略 send 返回值又立刻关闭连接：万一
        // EAGAIN，主机就要白等满 1 秒超时。这里立即重发几次（不 sleep，
        // 绝不阻塞事件循环），再 shutdown 写端，保证对端要么拿到回执、
        // 要么立刻看到 EOF。
        ssize_t sent = -1;
        for (int attempt = 0; attempt < 4; ++attempt) {
            sent = ::send(fd, &status, 1, MSG_NOSIGNAL);
            if (sent == 1) {
                break;
            }
            if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK ||
                             errno == EINTR)) {
                continue;
            }
            break;
        }
        ::shutdown(fd, SHUT_WR);
        DiagLog::instance().event("reply", "status=%c sent=%zd errno=%d", status,
                                  sent, errno);
    }

    fcitx::Instance *instance_;
    fcitx::AddonManager *manager_;
    int listenFd_ = -1;
    int reserveFd_ = -1;   // /dev/null，EMFILE 时释放以排空积压连接
    bool passive_ = false; // 接管失败标记，由心跳周期恢复
    ino_t boundInode_ = 0; // 自己 bind 的 socket 文件 inode（析构认领用）
    std::string socketDir_;
    std::string socketPath_;
    std::unique_ptr<fcitx::EventSourceIO> listenEvent_;
    std::unique_ptr<fcitx::EventSourceTime> heartbeat_;
    std::unique_ptr<fcitx::EventSource> heartbeatRetry_;
    std::map<ClientConn *, ClientSlot> clients_;

    // 诊断日志与常驻状态（不参与协议/提交决策）
    uint64_t seqCounter_ = 0;
    uint64_t currentSeq_ = 0;
    uint64_t heartbeatTicks_ = 0;
    uint64_t acceptedTotal_ = 0;
    uint64_t committedTotal_ = 0;
    uint64_t rejectedTotal_ = 0;
    uint64_t drainedTotal_ = 0;
    // 同焦点增量去重：手机语音输入每次发来的是「整段累积文本」而不是增量，
    // 原样提交会让窗口里的文字滚雪球式重复。记录上次提交到的 IC 与全文，
    // 新文本以其为前缀时只提交新增后缀；整段与上次完全相同则不提交。
    std::array<uint8_t, 16> lastCommitIcUuid_{};
    std::string lastCommittedText_;
    int lastAcceptErrno_ = 0;
    uint64_t suppressedAcceptErrors_ = 0;
    uint64_t suppressedDrains_ = 0;
    uint64_t suppressedClientLimits_ = 0;
    uint64_t suppressedRecovers_ = 0;
    uint64_t suppressedBindErrors_ = 0;
    uint64_t heartbeatRetryCount_ = 0;
    std::chrono::steady_clock::time_point lastBindErrorLog_;
    std::chrono::steady_clock::time_point lastAcceptErrorLog_;
    std::chrono::steady_clock::time_point lastDrainLog_;
    std::chrono::steady_clock::time_point lastClientLimitLog_;
    std::chrono::steady_clock::time_point lastRecoverLog_;
};

class SunshineInputFactory : public fcitx::AddonFactory {
public:
    fcitx::AddonInstance *create(fcitx::AddonManager *manager) override {
        return new SunshineInputAddon(manager);
    }
};

FCITX_ADDON_FACTORY(SunshineInputFactory);
