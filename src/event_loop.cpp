#include "diagnet/event_loop.hpp"

#include "diagnet/logger.hpp"

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstring>
#include <sys/eventfd.h>
#include <unistd.h>

// 监听fd事件；执行跨线程提交的任务；执行定时任务

namespace diagnet {

EventLoop::EventLoop()
    : threadId_(std::this_thread::get_id()),
      epollFd_(::epoll_create1(EPOLL_CLOEXEC)),
      wakeupFd_(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)),
      activeEvents_(32) {
    if (epollFd_ < 0 || wakeupFd_ < 0) {
        LOG_FATAL("Failed to create EventLoop descriptors: %s", std::strerror(errno));
    }
    addFd(wakeupFd_, EPOLLIN, [this](std::uint32_t) { handleWakeup(); });
}

EventLoop::~EventLoop() {
    ::close(wakeupFd_);
    ::close(epollFd_);
}

void EventLoop::loop() {
    assert(!looping_); // 不能重复进入同一个EventLoop的loop()
    assert(isInLoopThread()); // 必须在创建EventLoop的线程中运行
    looping_ = true;
    quit_.store(false);
    LOG_DEBUG("EventLoop started");

    while (!quit_.load()) {
        // 1. 处理 epoll 返回的 fd 就绪事件
        const int timeout = nextTimeoutMs();
        const int count = ::epoll_wait(epollFd_, activeEvents_.data(),
                                       static_cast<int>(activeEvents_.size()), timeout); // 返回就绪事件数量
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            LOG_ERROR("epoll_wait failed: %s", std::strerror(errno));
            break;
        }
        for (int i = 0; i < count; ++i) {
            const int fd = activeEvents_[static_cast<std::size_t>(i)].data.fd;
            const auto revents = activeEvents_[static_cast<std::size_t>(i)].events;
            const auto it = fdEvents_.find(fd);  // find找不到时会返回end迭代器
            if (it != fdEvents_.end()) {
                // 先复制回调：事件处理过程中可能注销并删除当前 fd 条目。
                auto callback = it->second.callback; // 回调过程中可能关闭连接并删除原条目
                callback(revents); // 即使原条目被删除，本次回调仍能安全完成
            }
        }
        if (static_cast<std::size_t>(count) == activeEvents_.size()) {
            activeEvents_.resize(activeEvents_.size() * 2); // 扩容
        }
        runExpiredTimers(); // 2.处理到期定时器任务
        doPendingFunctors(); // 3.处理跨线程提交的任务
    }
    looping_ = false;
    LOG_DEBUG("EventLoop stopped");
}

void EventLoop::quit() {
    quit_.store(true);
    wakeup();
}

void EventLoop::runInLoop(Functor callback) { // 跨线程任务的核心
    if (isInLoopThread()) { // 当前线程
        callback();
        return;
    }
    { // 其他线程：即跨线程提交的任务  控制锁的范围
        std::lock_guard<std::mutex> lock(pendingMutex_);
        pendingFunctors_.push_back(std::move(callback)); // 存入
    }
    wakeup();
}

bool EventLoop::addFd(int fd, std::uint32_t events, FdCallback callback) {
    epoll_event event{};
    event.events = events;
    event.data.fd = fd;
    if (::epoll_ctl(epollFd_, EPOLL_CTL_ADD, fd, &event) != 0) {
        LOG_ERROR("EPOLL_CTL_ADD fd=%d failed: %s", fd, std::strerror(errno));
        return false;
    }
    fdEvents_[fd] = FdEvent{events, std::move(callback)};
    return true;
}

void EventLoop::updateFd(int fd, std::uint32_t events) { // 按需修改关注事件，例如添加或移除 EPOLLOUT
    const auto it = fdEvents_.find(fd);
    if (it == fdEvents_.end()) { // 没找到
        return;
    }
    epoll_event event{};
    event.events = events;
    event.data.fd = fd;
    if (::epoll_ctl(epollFd_, EPOLL_CTL_MOD, fd, &event) != 0) { // 修改
        LOG_ERROR("EPOLL_CTL_MOD fd=%d failed: %s", fd, std::strerror(errno));
        return;
    }
    it->second.events = events;
}

void EventLoop::removeFd(int fd) {
    if (fdEvents_.erase(fd) == 0) { // 返回值为删除的数量
        return;
    }
    if (::epoll_ctl(epollFd_, EPOLL_CTL_DEL, fd, nullptr) != 0 && errno != ENOENT) {
        LOG_DEBUG("EPOLL_CTL_DEL fd=%d: %s", fd, std::strerror(errno));
    }
}

TimerId EventLoop::runAfter(std::chrono::milliseconds delay, TimerCallback callback) {
    // 一次性定时器
    return addTimer(delay, std::chrono::milliseconds{0}, std::move(callback));
}

TimerId EventLoop::runEvery(std::chrono::milliseconds interval, TimerCallback callback) {
    // 周期定时器
    return addTimer(interval, interval, std::move(callback));
}

TimerId EventLoop::addTimer(std::chrono::milliseconds delay,
                            std::chrono::milliseconds interval, TimerCallback callback) {
    const TimerId id = nextTimerId_.fetch_add(1);
    // timers_ 只在 EventLoop 线程修改，注册操作统一通过 runInLoop() 转入该线程。
    runInLoop([this, id, delay, interval, callback = std::move(callback)]() mutable {
        timers_[id] = Timer{id, std::chrono::steady_clock::now() + delay, interval,
                            std::move(callback)};
    });
    return id;
}

void EventLoop::cancelTimer(TimerId id) {
    runInLoop([this, id] { timers_.erase(id); });
}

// eventfd不传输任务内容，只传输一个通知
void EventLoop::wakeup() { 
    const std::uint64_t one = 1;
    const auto result = ::write(wakeupFd_, &one, sizeof(one));
    (void)result;
}

void EventLoop::handleWakeup() { // 读取并清空 eventfd 计数器，解除其可读状态
    std::uint64_t value = 0;
    const auto result = ::read(wakeupFd_, &value, sizeof(value));
    (void)result;
}

void EventLoop::doPendingFunctors() {
    std::vector<Functor> callbacks; // 本地任务数组，元素类型为 std::function<void()>
    {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        callbacks.swap(pendingFunctors_); // 取出当前全部任务，并将共享队列清空
    } // 离开作用域后自动解锁，再执行任务
    for (auto& callback : callbacks) {
        callback();
    }
    // swap好处：避免回调重复获取锁导致死锁；降低持锁时间；执行任务时其他线程仍可正常提交任务
}

int EventLoop::nextTimeoutMs() const {
    if (timers_.empty()) { // 没有定时器，允许一直等
        return -1;
    }
    auto earliest = std::chrono::steady_clock::time_point::max(); // 无穷远的未来
    for (const auto& item : timers_) {
        earliest = std::min(earliest, item.second.when); // 循环遍历取最近的到期时间
    }
    const auto now = std::chrono::steady_clock::now();
    if (earliest <= now) {
        return 0; // 已经有定时器到期了 不再等待
    }
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(earliest - now);
    return std::max(1, static_cast<int>(remaining.count() + 1)); // 最多再等待的时间
}

void EventLoop::runExpiredTimers() {
    const auto now = std::chrono::steady_clock::now();
    std::vector<Timer> expired;
    for (auto it = timers_.begin(); it != timers_.end();) {
        if (it->second.when <= now) {
            expired.push_back(std::move(it->second)); // 把到期定时器移入待执行列表
            it = timers_.erase(it); // erase() 返回下一个有效迭代器
        } else {
            ++it;
        }
    }
    for (auto& timer : expired) {
        if (timer.interval.count() > 0) { // interval 大于 0 表示需要周期执行
            // 先重新注册下一次任务，再执行回调，使回调能够取消自身。
            Timer next = timer;
            next.when = now + timer.interval; // 下一次的到期时间
            timers_[next.id] = next; // 先安排下一次执行
        }
        timer.callback(); // 执行本次到期回调
    }
}

} // namespace diagnet
