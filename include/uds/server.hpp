#pragma once

#include "uds/did_store.hpp"
#include "uds/dtc_store.hpp"
#include "uds/security.hpp"
#include "uds/types.hpp"

#include <chrono>
#include <cstddef>

namespace uds {

class FlashMemory;

// UDS服务器运行参数配置
struct ServerConfig {
    std::chrono::milliseconds s3Timeout{5000}; // S3会话超时（毫秒）：非默认会话下，超过5秒没有诊断请求将自动退会默认
    std::uint16_t p2Ms{50}; // P2服务器响应时间（毫秒）：ECU收到请求后，必须在50毫秒内开始响应
    std::uint16_t p2StarMs{5000}; // P2*扩展响应时间（毫秒）：当ECU处理时间超过P2时，先回一个 7F <SID> 78，然后把超时放宽至5秒继续等待
    std::size_t maxDidsPerRead{16}; // 单次0x22最多读16个DID
    SecurityConfig security; // 安全访问策略
};

class UdsServer {
public:
    UdsServer(DidStore& dids, DtcStore& dtcs, ServerConfig config = {},
              SecurityAccess::SeedGenerator seedGenerator = {}, FlashMemory* flash = nullptr);

    Bytes handleRequest(const Bytes& request, TimePoint now = std::chrono::steady_clock::now());
    void onTick(TimePoint now = std::chrono::steady_clock::now());

    Session session() const { return session_; }
    bool securityUnlocked() const { return security_.unlocked(); }
    std::size_t sessionTimeoutCount() const { return sessionTimeouts_; }

private:
    Bytes handleSessionControl(const Bytes& request);
    Bytes handleSecurityAccess(const Bytes& request, TimePoint now);
    Bytes handleReadDid(const Bytes& request);
    Bytes handleWriteDid(const Bytes& request);
    Bytes handleReadDtc(const Bytes& request);
    Bytes handleClearDtc(const Bytes& request);
    Bytes handleRequestDownload(const Bytes& request);
    Bytes handleTransferData(const Bytes& request);
    Bytes handleRequestTransferExit(const Bytes& request);
    Bytes handleTesterPresent(const Bytes& request);
    void expireSessionIfNeeded(TimePoint now);
    bool inExtendedSession() const { return session_ == Session::Extended; }

    DidStore& dids_;
    DtcStore& dtcs_;
    ServerConfig config_;
    SecurityAccess security_;
    FlashMemory* flash_{nullptr}; // 可选M3能力，由ECU进程持有，生命周期覆盖所有连接
    Session session_{Session::Default};
    TimePoint lastActivity_{std::chrono::steady_clock::now()};
    std::size_t sessionTimeouts_{0};
};

} // namespace uds
