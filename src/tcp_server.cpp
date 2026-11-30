#include "diagnet/tcp_server.hpp"

#include "diagnet/logger.hpp"

#include <cerrno>
#include <cstring>
#include <sys/socket.h>

namespace diagnet {

TcpServer::TcpServer(EventLoop& loop, std::string bindIp, std::uint16_t port)
    : loop_(loop), bindIp_(std::move(bindIp)), requestedPort_(port) {}

void TcpServer::start() {
    if (listening_) {
        return;
    }
    listenSocket_ = Socket::createTcp();
    if (!listenSocket_.valid() || !setReuseAddress(listenSocket_.fd(), true) ||
        !bindIpv4(listenSocket_.fd(), bindIp_, requestedPort_) || !listenSocket(listenSocket_.fd())) {
        LOG_ERROR("TCP server bind/listen failed on %s:%u: %s", bindIp_.c_str(), requestedPort_,
                  std::strerror(errno));
        listenSocket_.reset();
        return;
    }
    localPort_ = diagnet::localPort(listenSocket_.fd());
    listening_ = true;
    loop_.runInLoop([this] { startInLoop(); });
}

void TcpServer::startInLoop() {
    if (!listening_ || !listenSocket_.valid()) {
        return;
    }
    loop_.addFd(listenSocket_.fd(), EPOLLIN, [this](std::uint32_t) { handleAccept(); });
    LOG_INFO("TCP server listening on %s:%u", bindIp_.c_str(), localPort_);
}

void TcpServer::stop() { // 停止监听并关闭全部已建立连接
    loop_.runInLoop([this] { stopInLoop(); });
}

void TcpServer::stopInLoop() { // 在 EventLoop 线程中执行停止和清理
    if (listenSocket_.valid()) {
        loop_.removeFd(listenSocket_.fd());
        listenSocket_.reset();
    }
    listening_ = false;
    std::vector<TcpConnectionPtr> connections;
    connections.reserve(connections_.size());
    for (const auto& item : connections_) {
        connections.push_back(item.second);
    }
    connections_.clear();
    for (const auto& connection : connections) {
        connection->setCloseCallback(nullptr); // 连接表已统一清空，取消内部关闭回调以避免重复清理
        connection->forceClose(); // 注销事件并关闭连接
    }
}

void TcpServer::handleAccept() {
    while (true) {
        sockaddr_in peer{};
        socklen_t length = sizeof(peer);
        const int fd = ::accept4(listenSocket_.fd(), reinterpret_cast<sockaddr*>(&peer), &length,
                                 SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                LOG_WARN("accept failed: %s", std::strerror(errno));
            }
            return;
        }
        auto connection = std::make_shared<TcpConnection>(loop_, Socket(fd), ipv4ToString(peer),
                                                          networkPort(peer));
        connection->setConnectionCallback(connectionCallback_);
        connection->setMessageCallback(messageCallback_);
        connection->setWriteCompleteCallback(writeCompleteCallback_);
        connection->setCloseCallback([this](const TcpConnectionPtr& closed) { removeConnection(closed); });
        connections_[fd] = connection;
        connection->start();
        LOG_INFO("Accepted TCP connection fd=%d from %s:%u", fd, connection->peerIp().c_str(),
                 connection->peerPort());
    }
}

void TcpServer::removeConnection(const TcpConnectionPtr& connection) {
    connections_.erase(connection->fd());
}

} // namespace diagnet
