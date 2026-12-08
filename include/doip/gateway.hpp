#pragma once

#include "diagnet/tcp_server.hpp"
#include "doip/can_worker.hpp"
#include "doip/protocol.hpp"
#include "uds/server.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>

namespace doip {

struct GatewayConfig {
    // 网络监听参数
    std::string bindIp{"0.0.0.0"};
    std::uint16_t port{13400};

    std::uint16_t logicalAddress{0x0000}; // 网关自身逻辑地址
    std::uint16_t ethernetTarget{0x0001}; // 网关进程内的ECU-A
    std::uint16_t canTarget{0x0002}; // CAN后面的ECU-B
    std::set<std::uint16_t> testerAddresses{0x0E80}; // 允许的诊断仪地址
    std::size_t maxConnections{8};
    std::size_t maxDiagnosticBytes{uds::kMaxUdsPayload};

    // Alive Check
    // 连续5秒没有合法的DoIP活动，网关就发送Alive Check Request
    std::chrono::milliseconds inactivityTimeout{5000}; 
    std::chrono::milliseconds aliveResponseTimeout{2000}; // 诊断仪需要在2秒内回复
    
    // CAN路由
    std::chrono::milliseconds canResponseTimeout{1500};
    std::chrono::milliseconds canExtendedResponseTimeout{6000};
    CanConfig can; // CAN子系统的启动参数
};

struct GatewayStats {
    std::size_t localRequests{0}; // 本地ECU-A接收的诊断请求数
    std::size_t canRequests{0}; // 发往CAN的请求数
    std::size_t canResponses{0}; // 从CAN收到并转发的响应数
    std::size_t canTimeouts{0}; // CAN路由的超时次数
    std::size_t protocolErrors{0}; // DoIP协议和连接管理错误数
};

class Gateway {
public:
    Gateway(diagnet::EventLoop& loop, uds::DidStore& dids, uds::DtcStore& dtcs,
            GatewayConfig config, uds::ServerConfig serverConfig = {},
            uds::FlashMemory* flash = nullptr);
    ~Gateway();

    bool start();
    void stop();
    std::uint16_t localPort() const { return transport_.localPort(); }
    GatewayStats stats() const { return stats_; }

private:

    // 每条诊断仪TCP连接一套状态：一个DoIP tester连接在Gateway中的完整会话上下文
    struct Peer {
        Peer(diagnet::TcpConnectionPtr connectionValue, uds::DidStore& dids,
             uds::DtcStore& dtcs, const uds::ServerConfig& config, uds::FlashMemory* flash)
            : connection(std::move(connectionValue)), server(dids, dtcs, config, {}, flash),
              lastActivity(std::chrono::steady_clock::now()) {}

        diagnet::TcpConnectionPtr connection; // 保存这条TCP连接
        Decoder decoder; // 每个Peer都要有自己独立的Decoder，因为TCP是会出现半包的
        uds::UdsServer server; // 每个Peer独立的本地ECU-A的UDS处理入口
        bool routingActive{false}; // 这条TCP连接是否已完成DoIP路由激活
        bool closing{false}; // Gateway已决定关闭该连接，但还在:先发送剩余数据，再关闭

        // canBusy标记某个tester是否还有CAN事务未结束，防止该Peer继续提交诊断请求
        bool canBusy{false}; // 该tester是否拥有一个尚未结束的CAN诊断路由
        bool aliveCheckPending{false}; // 已经发出Alive Check，正在等待回复
        std::uint16_t testerAddress{0}; 
        uds::TimePoint lastActivity; // 最近一次收到DoIP消息的时间
        uds::TimePoint aliveDeadline; // Alive Check回复截止时间
    };

    // 全局唯一的CAN在途路由
    // 保护全局唯一的CAN通道，同时记录请求归属和响应路由信息
    struct CanPending {
        int testerFd{-1}; // 找到请求属于哪一条TCP连接
        std::uint16_t testerAddress{0}; // 返回DoIP响应时填写target
        std::uint16_t targetAddress{0}; // 返回DoIP响应时填写source
        uds::Byte requestService{0}; // 判断收到的响应SID是否匹配
        bool responseExpected{true}; // 是否等待UDS响应
        diagnet::TimerId timeoutTimer{0}; // CAN路由超时定时器
    };

    void onConnection(const diagnet::TcpConnectionPtr& connection);
    void onMessage(const diagnet::TcpConnectionPtr& connection, diagnet::Buffer* input);
    void handleMessage(Peer& peer, const Message& message);
    void handleRoutingActivation(Peer& peer, const Message& message);
    void handleDiagnostic(Peer& peer, const Message& message);
    void handleHousekeeping();
    void sendMessage(Peer& peer, const uds::Bytes& message);
    void sendGenericNack(Peer& peer, GenericNackCode code, bool close);
    void sendDiagnosticNack(Peer& peer, std::uint16_t source, std::uint16_t target,
                            DiagnosticNackCode code, const uds::Bytes& request, bool close = false);
    void closeAfterFlush(Peer& peer);
    void clearCanPending();
    void armCanTimeout(std::chrono::milliseconds timeout);
    void onCanResponse(const uds::Bytes& payload);
    void onCanTxComplete(bool success, const std::string& message);
    void onCanError(const std::string& message);
    static bool expectsResponse(const uds::Bytes& request);

    diagnet::EventLoop& loop_;
    uds::DidStore& dids_;
    uds::DtcStore& dtcs_;
    GatewayConfig config_;
    uds::ServerConfig serverConfig_;
    uds::FlashMemory* flash_{nullptr};
    diagnet::TcpServer transport_;
    CanWorker canWorker_;
    std::unordered_map<int, std::unique_ptr<Peer>> peers_;
    std::optional<CanPending> canPending_; // 全局唯一的CAN在途路由
    diagnet::TimerId housekeepingTimer_{0};
    bool started_{false};
    GatewayStats stats_;
};

} // namespace doip
