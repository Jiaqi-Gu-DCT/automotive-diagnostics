#pragma once

#include "diagnet/tcp_connection.hpp"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace diagnet {

class TcpServer {
public:
    TcpServer(EventLoop& loop, std::string bindIp, std::uint16_t port);

    void start();
    void stop();
    std::uint16_t localPort() const { return localPort_; }

    void setConnectionCallback(ConnectionCallback callback) { connectionCallback_ = std::move(callback); }
    void setMessageCallback(MessageCallback callback) { messageCallback_ = std::move(callback); }
    void setWriteCompleteCallback(WriteCompleteCallback callback) { writeCompleteCallback_ = std::move(callback); }

private:
    void startInLoop();
    void stopInLoop();
    void handleAccept();
    void removeConnection(const TcpConnectionPtr& connection);

    EventLoop& loop_;
    std::string bindIp_;
    std::uint16_t requestedPort_;
    std::uint16_t localPort_{0};
    Socket listenSocket_;
    bool listening_{false};
    std::unordered_map<int, TcpConnectionPtr> connections_;
    ConnectionCallback connectionCallback_;
    MessageCallback messageCallback_;
    WriteCompleteCallback writeCompleteCallback_;
};

} // namespace diagnet
