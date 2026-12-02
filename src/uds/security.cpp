#include "uds/security.hpp"

#include <random>

// 安全访问状态机
// 只负责安全状态，不解析完整的0x27报文

namespace uds {

SecurityAccess::SecurityAccess(SecurityConfig config, SeedGenerator generator)
    : config_(config), generator_(std::move(generator)) {
    if (!generator_) { // 未提供生成器
        generator_ = [] { // 默认使用随机设备生成种子，每次seed均相同，结果可复现
            static std::random_device random;
            return random();
        };
    }
}

SecurityAccess::Result SecurityAccess::requestSeed(Byte subFunction, TimePoint now) { // 27 01
    // 处理锁定期
    clearExpiredLockout(now);
    if (lockedOut(now)) { // 仍在锁定期
        return Result{Nrc::RequiredTimeDelayNotExpired, 0}; // 0x37，需要等待时间延迟
    }
    if (subFunction != 0x01) { // 子功能检查，是否为默认会话
        return Result{Nrc::SubFunctionNotSupported, 0}; // 0x12
    }
    if (unlocked_) { // 已解锁 返回0种子（告知不需要再提交key）
        return Result{Nrc::None, 0};
    }

    // 未解锁，生成seed，等待key状态
    seed_ = generator_();
    if (seed_ == 0) { // 全0给已解锁状态，如果全0则替换为1
        seed_ = 1;
    }
    pendingSubFunction_ = subFunction;
    awaitingKey_ = true;
    return Result{Nrc::None, seed_};
}

Nrc SecurityAccess::submitKey(Byte subFunction, std::uint32_t key, TimePoint now) { // 27 02
    // 检查锁定期和子功能
    clearExpiredLockout(now);
    if (lockedOut(now)) {
        return Nrc::RequiredTimeDelayNotExpired;
    }
    if (subFunction != 0x02) {
        return Nrc::SubFunctionNotSupported;
    }

    // 检查请求顺序
    if (!awaitingKey_ || pendingSubFunction_ != 0x01) {
        return Nrc::RequestSequenceError; // 0x24
    }
    awaitingKey_ = false; // 清除等待状态
    // key是正确的
    if (key == computeKey(seed_)) {
        unlocked_ = true;
        failedAttempts_ = 0;
        return Nrc::None;
    }

    // key是错误的
    ++failedAttempts_;
    if (failedAttempts_ >= config_.maxAttempts) {
        lockedUntil_ = now + config_.lockout; // 增加锁定期
        return Nrc::ExceededNumberOfAttempts; // 0x36
    }
    return Nrc::InvalidKey; // 0x35
}

// 复位安全状态
void SecurityAccess::resetForSessionChange() {
    // 会话切换要求重新解锁，但无法绕过安全锁定期
    unlocked_ = false;
    awaitingKey_ = false;
    pendingSubFunction_ = 0;
    seed_ = 0;
    // Failed-attempt history and lockout intentionally survive session changes,
    // preventing a tester from bypassing delay by switching sessions.
}

void SecurityAccess::clearExpiredLockout(TimePoint now) {
    // 若当前时间超过锁定期，则清除锁定状态和失败尝试计数
    if (lockedUntil_ != TimePoint{} && now >= lockedUntil_) {
        lockedUntil_ = TimePoint{};
        failedAttempts_ = 0;
    }
}

// 密钥算法（简单）
std::uint32_t SecurityAccess::computeKey(std::uint32_t seed) {
    // 循环左移7位，异或0xA5A55A5A
    const std::uint32_t rotated = (seed << 7) | (seed >> 25);
    return rotated ^ 0xA5A55A5AU;
}

} // namespace uds
