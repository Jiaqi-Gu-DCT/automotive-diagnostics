#pragma once

#include "diagnet/tcp_client.hpp"
#include "doip/protocol.hpp"

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <string>

// 把一次诊断请求组织成：路由激活后入队，发送DoIP 8001，先等ACK，再等UDS，
// 0x78延长等待，最终校验地址和SID后完成的串行异步状态机。

namespace doip {

// 错误
enum class ClientError {
    None, // 表示Client没有发生自身定义的传输或协议调度错误
    Timeout,
    Disconnected,
    ProtocolError,
    QueueFull,
    InvalidRequest, // UDS请求为空或超过项目允许的最大UDS长度
    RoutingActivationRejected,
    DiagnosticNack,
};

// Client最终交给上层的内容
struct ClientResult {
    uds::Bytes response; // 纯粹的UDS响应
    ClientError error{ClientError::None}; // 错误
    std::string message; // 消息
    bool transportOk() const { return error == ClientError::None; } // Client本次请求调度没有报告错误
    // Client自身无错误，且UDS响应不是7F SID NRC
    bool positive() const { return transportOk() && !uds::isNegativeResponse(response); }
};

class Client {
public:
    using ResponseCallback = std::function<void(const ClientResult&)>;
    using ConnectCallback = std::function<void(bool, const std::string&)>;
    using IdleCallback = std::function<void()>;

    Client(diagnet::EventLoop& loop, std::uint16_t testerAddress = 0x0E80); // 默认诊断仪地址 0X0E80
    ~Client();

    void connect(const std::string& ip, std::uint16_t port);
    void disconnect();
    void request(std::uint16_t target, uds::Bytes request, ResponseCallback callback);
    bool connected() const { return routingActive_; } // 是否达到可以发送诊断请求的状态
    std::size_t pendingRequests() const { return queue_.size() + (active_ ? 1U : 0U); }

    void setConnectCallback(ConnectCallback callback) { connectCallback_ = std::move(callback); }
    void setIdleCallback(IdleCallback callback) { idleCallback_ = std::move(callback); }

private:
    // 核心数据结构，每一个诊断请求都会被包装为一个Pending
    struct Pending {
        std::uint16_t target{0}; // 目标ECU的DoIP逻辑地址（0x0001：网关内部ECU-A；0x0002：CAN后的ECU-B）
        uds::Bytes request; // 纯粹的UDS请求（如，22 F1 90）
        ResponseCallback callback; // 该请求结束时调用的业务回调
        diagnet::TimerId timeoutTimer{0}; // 当前阶段的超时定时器
        bool acknowledged{false}; // 表示是否收到合法的DoIP Diagnostic Positive ACK
    };

    void onConnection(const diagnet::TcpConnectionPtr& connection);
    void onTransportError(const std::string& error);
    void onMessage(const diagnet::TcpConnectionPtr& connection, diagnet::Buffer* input);
    void handleMessage(const Message& message);
    void handleRoutingResponse(const Message& message);
    void handleAck(const Message& message);
    void handleDiagnostic(const Message& message);
    void sendNext();
    void armTimeout(std::chrono::milliseconds timeout);
    void completeActive(ClientResult result);
    void failAll(ClientError error, const std::string& message);
    static bool expectsResponse(const uds::Bytes& request);

    diagnet::EventLoop& loop_;
    std::uint16_t testerAddress_;
    diagnet::TcpClient transport_;
    Decoder decoder_;
    bool tcpConnected_{false}; // TCP已连接
    bool routingActive_{false}; // 路由激活成功，可以发送诊断请求
    bool connecting_{false}; // 正在经历TCP建立连接或路由激活过程中
    bool connectNotified_{false}; // 本轮建立连接的结果是否已经通知上层
    diagnet::TimerId routingTimer_{0};
    std::optional<Pending> active_; // 正在执行的请求，最多一个
    std::deque<Pending> queue_; // 等待执行的请求，先进先出
    std::chrono::milliseconds ackTimeout_{500};
    std::chrono::milliseconds p2_{1000};
    std::chrono::milliseconds p2Star_{5000};
    // P2是ECU处理时间，不包含DoIP转发、ISO-TP分帧和流控耗时。
    std::chrono::milliseconds transportMargin_{1500};
    ConnectCallback connectCallback_;
    IdleCallback idleCallback_;
};

const char* clientErrorName(ClientError error);

} // namespace doip
