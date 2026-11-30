#include "diagnet/event_loop.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <thread>

using namespace std::chrono_literals;

TEST(EventLoop, OneShotAndPeriodicTimers) { // 测试用例：测试套件名，测试用例名
    diagnet::EventLoop loop;
    int oneShot = 0;
    int periodic = 0;
    diagnet::TimerId periodicId = 0;
    bool watchdogFired = false;

    loop.runAfter(15ms, [&] { ++oneShot; });
    periodicId = loop.runEvery(10ms, [&] {
        ++periodic;
        if (periodic == 3) {
            loop.cancelTimer(periodicId);
            loop.runAfter(10ms, [&] { loop.quit(); });
        }
    });
    loop.runAfter(2s, [&] {
        watchdogFired = true;
        loop.quit();
    });
    loop.loop();

    EXPECT_FALSE(watchdogFired); // 应由定时器正常结束，而不是由 2 秒看门狗触发退出
    EXPECT_EQ(oneShot, 1); // 一次性定时器只运行了一次
    EXPECT_EQ(periodic, 3); // 周期定时器只运行了三次
}

TEST(EventLoop, CrossThreadPostingWakesEpollWait) {
    diagnet::EventLoop loop;
    std::atomic<int> value{0};
    std::thread producer([&] {
        loop.runInLoop([&] {
            value.store(42);
            loop.quit();
        });
    });
    loop.loop();
    producer.join();
    EXPECT_EQ(value.load(), 42);
}
