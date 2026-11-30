#pragma once

#include "diagnet/tcp_connection.hpp"

#include <cstdint>
#include <functional>
#include <string>

namespace diagnet {

class TcpClient {
public:
    using ErrorCallback = std::function<void(const std::string&)>;

    explicit TcpClient(EventLoop& loop) : loop_(loop) {}

    void connect(const std::string& serverIp, std::uint16_t serverPort);
    void disconnect();
    TcpConnectionPtr connection() const { return connection_; }

    void setConnectionCallback(ConnectionCallback callback) { connectionCallback_ = std::move(callback); }
    void setMessageCallback(MessageCallback callback) { messageCallback_ = std::move(callback); }
    void setErrorCallback(ErrorCallback callback) { errorCallback_ = std::move(callback); }

private:
    void handleConnectEvent(std::uint32_t events);
    void disconnectInLoop();

    EventLoop& loop_;
    Socket socket_;
    bool connecting_{false};
    std::string serverIp_;
    std::uint16_t serverPort_{0};
    TcpConnectionPtr connection_;
    ConnectionCallback connectionCallback_;
    MessageCallback messageCallback_;
    ErrorCallback errorCallback_;
};

} // namespace diagnet
