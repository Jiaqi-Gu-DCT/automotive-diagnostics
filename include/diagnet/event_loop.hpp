#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <sys/epoll.h>
#include <thread>
#include <unordered_map>
#include <vector>

namespace diagnet {

using TimerId = std::uint64_t;

// 每个线程一个 Reactor。网络对象通过 runInLoop() 提交跨线程任务，
// 使 fd、连接状态和缓冲区只在 EventLoop 所属线程中修改。
class EventLoop {
public:
    // 别名
    using FdCallback = std::function<void(std::uint32_t)>;
    using Functor = std::function<void()>;
    using TimerCallback = std::function<void()>;

    EventLoop();
    ~EventLoop();

    EventLoop(const EventLoop&) = delete;
    EventLoop& operator=(const EventLoop&) = delete;

    void loop();
    void quit();
    bool isInLoopThread() const { return std::this_thread::get_id() == threadId_; }

    void runInLoop(Functor callback);
    bool addFd(int fd, std::uint32_t events, FdCallback callback);
    void updateFd(int fd, std::uint32_t events);
    void removeFd(int fd);

    TimerId runAfter(std::chrono::milliseconds delay, TimerCallback callback);
    TimerId runEvery(std::chrono::milliseconds interval, TimerCallback callback);
    void cancelTimer(TimerId id);

private:
    struct FdEvent {
        std::uint32_t events{0}; // 关注哪些事件
        FdCallback callback; // 事件发生后执行的回调
    };
    struct Timer {
        TimerId id{0};
        std::chrono::steady_clock::time_point when; // 到期时间（steady_clock单调向前增长）
        std::chrono::milliseconds interval{0}; // 周期间隔；0 表示一次性定时器
        TimerCallback callback; // 到期后执行的回调
    };

    TimerId addTimer(std::chrono::milliseconds delay, std::chrono::milliseconds interval,
                     TimerCallback callback);
    void wakeup();
    void handleWakeup();
    void doPendingFunctors();
    void runExpiredTimers();
    int nextTimeoutMs() const;

    const std::thread::id threadId_;
    const int epollFd_;
    const int wakeupFd_;
    std::atomic<bool> quit_{false};
    bool looping_{false};
    std::unordered_map<int, FdEvent> fdEvents_;
    std::vector<epoll_event> activeEvents_;
    std::map<TimerId, Timer> timers_;
    std::atomic<TimerId> nextTimerId_{1};
    std::mutex pendingMutex_;
    std::vector<Functor> pendingFunctors_;
};

} // namespace diagnet
