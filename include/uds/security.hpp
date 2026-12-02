#pragma once

#include "uds/types.hpp"

#include <cstdint>
#include <functional>

namespace uds {

struct SecurityConfig {
    std::uint32_t maxAttempts{3}; // 最多允许的尝试次数
    std::chrono::milliseconds lockout{10000}; // 超限后锁定10秒
};

class SecurityAccess {
public:
    using SeedGenerator = std::function<std::uint32_t()>; // seed生成器函数类型
    struct Result {
        Nrc nrc{Nrc::None}; // 否定响应码
        std::uint32_t seed{0}; // 种子
    };

    explicit SecurityAccess(SecurityConfig config = {}, SeedGenerator generator = {});

    Result requestSeed(Byte subFunction, TimePoint now);
    Nrc submitKey(Byte subFunction, std::uint32_t key, TimePoint now);
    void resetForSessionChange();

    bool unlocked() const { return unlocked_; }
    std::uint32_t failedAttempts() const { return failedAttempts_; }
    // 判断是否还在锁定期
    bool lockedOut(TimePoint now) const { return now < lockedUntil_; }

    // Deliberately simple and deterministic for a teaching ECU. Production
    // projects must replace this with the OEM's security algorithm/HSM.
    static std::uint32_t computeKey(std::uint32_t seed);

private:
    void clearExpiredLockout(TimePoint now);

    SecurityConfig config_;
    SeedGenerator generator_;
    bool unlocked_{false};
    bool awaitingKey_{false};
    Byte pendingSubFunction_{0};
    std::uint32_t seed_{0};
    std::uint32_t failedAttempts_{0};
    TimePoint lockedUntil_{};
};

} // namespace uds
