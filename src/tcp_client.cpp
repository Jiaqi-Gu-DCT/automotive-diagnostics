#include "diagnet/tcp_client.hpp"

#include "diagnet/logger.hpp"

#include <cerrno>
#include <cstring>
#include <sys/socket.h>

namespace diagnet {

void TcpClient::connect(const std::string& serverIp, std::uint16_t serverPort) {
    if (connecting_ || connection_) {
        return; // 正在连接或已经连接时，不重复发起连接
    }
    serverIp_ = serverIp;
    serverPort_ = serverPort;
    socket_ = Socket::createTcp();
    if (!socket_.valid()) {
        if (errorCallback_) { // 若用户提前注册过错误回调，就把错误原因告知用户
            errorCallback_("cannot create TCP socket");
        }
        return;
    }
    const sockaddr_in address = makeIpv4Address(serverIp_, serverPort_);
    const int result = ::connect(socket_.fd(), reinterpret_cast<const sockaddr*>(&address), sizeof(address));
    if (result != 0 && errno != EINPROGRESS) {
        const std::string error = std::strerror(errno);
        socket_.reset();
        if (errorCallback_) {
            errorCallback_(error);
        }
        return;
    }
    connecting_ = true;
    loop_.runInLoop([this] {
        if (connecting_) {
            loop_.addFd(socket_.fd(), EPOLLOUT, [this](std::uint32_t events) { handleConnectEvent(events); });
        }
    });
}

void TcpClient::handleConnectEvent(std::uint32_t) {
    if (!connecting_) {
        return;
    }
    int error = 0;
    socklen_t length = sizeof(error);
    ::getsockopt(socket_.fd(), SOL_SOCKET, SO_ERROR, &error, &length); // error == 0 才表示连接成功
    loop_.removeFd(socket_.fd());
    connecting_ = false;
    if (error != 0) {
        socket_.reset();
        if (errorCallback_) {
            errorCallback_(std::strerror(error));
        }
        return;
    }

    connection_ = std::make_shared<TcpConnection>(loop_, std::move(socket_), serverIp_, serverPort_);
    connection_->setConnectionCallback(connectionCallback_);
    connection_->setMessageCallback(messageCallback_);
    connection_->setCloseCallback([this](const TcpConnectionPtr&) { connection_.reset(); });
    connection_->start();
}

void TcpClient::disconnect() {
    loop_.runInLoop([this] { disconnectInLoop(); });
}

void TcpClient::disconnectInLoop() {
    if (connecting_) {
        loop_.removeFd(socket_.fd());
        socket_.reset();
        connecting_ = false;
    }
    if (connection_) {
        auto connection = std::move(connection_);
        connection->setCloseCallback(nullptr); // 取消内部关闭回调，避免与当前清理流程重复
        connection->forceClose(); // 注销事件并关闭连接
    }
}

} // namespace diagnet
