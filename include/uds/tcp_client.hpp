#pragma once

#include "diagnet/tcp_client.hpp"
#include "uds/frame_codec.hpp"

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <string>

namespace uds {

enum class ClientError { None, Timeout, Disconnected, ProtocolError, QueueFull, InvalidRequest };

struct ClientResult {
    Bytes response;
    ClientError error{ClientError::None};
    std::string message;

    bool transportOk() const { return error == ClientError::None; }
    bool positive() const { return transportOk() && !isNegativeResponse(response); }
};

class UdsTcpClient {
public:
    using ResponseCallback = std::function<void(const ClientResult&)>;
    using ConnectCallback = std::function<void(bool, const std::string&)>;
    using IdleCallback = std::function<void()>;

    explicit UdsTcpClient(diagnet::EventLoop& loop);
    ~UdsTcpClient();

    void connect(const std::string& ip, std::uint16_t port);
    void disconnect();
    void request(Bytes request, ResponseCallback callback);
    bool connected() const { return connected_; }
    std::size_t pendingRequests() const;

    void setConnectCallback(ConnectCallback callback) { connectCallback_ = std::move(callback); }
    void setIdleCallback(IdleCallback callback) { idleCallback_ = std::move(callback); }

private:
    struct Pending {
        Bytes request;
        ResponseCallback callback;
        diagnet::TimerId timeoutTimer{0}; // 同一时刻只有一个超时定时器 
    };

    void onConnection(const diagnet::TcpConnectionPtr& connection);
    void onMessage(const diagnet::TcpConnectionPtr& connection, diagnet::Buffer* input);
    void onFrame(const Bytes& response);
    void onTransportError(const std::string& error);
    void sendNext();
    void armTimeout(std::chrono::milliseconds timeout);
    void completeActive(ClientResult result);
    void failAll(ClientError error, const std::string& message);
    static bool expectsResponse(const Bytes& request);

    diagnet::EventLoop& loop_;
    diagnet::TcpClient transport_;
    DirectTcpFrameDecoder decoder_;
    bool connected_{false};
    bool connecting_{false};
    bool connectNotified_{false}; // 本次连接的结果是否通知了用户
    std::optional<Pending> active_; // 已发送、正在等待响应的请求，同一时刻最多只有一个（C++17）
    std::deque<Pending> queue_; // 已提交但还没发送的请求，FIFO队列，可以有很多
    std::chrono::milliseconds p2_{200};
    std::chrono::milliseconds p2Star_{2000};
    ConnectCallback connectCallback_;
    IdleCallback idleCallback_;
};

} // namespace uds
