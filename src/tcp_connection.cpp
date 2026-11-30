#include "diagnet/tcp_connection.hpp"

#include "diagnet/logger.hpp"

#include <cerrno>
#include <cstring>
#include <sys/socket.h>

namespace diagnet {

TcpConnection::TcpConnection(EventLoop& loop, Socket socket, std::string peerIp,
                             std::uint16_t peerPort)
    : loop_(loop), socket_(std::move(socket)), peerIp_(std::move(peerIp)), peerPort_(peerPort) {}

void TcpConnection::start() {
    auto self = shared_from_this();
    loop_.runInLoop([self] { self->startInLoop(); });
}

void TcpConnection::startInLoop() {
    if (eventsRegistered_) {
        return;
    }
    state_.store(State::Connected);
    eventsRegistered_ = loop_.addFd(socket_.fd(), events_,
                                    [self = shared_from_this()](std::uint32_t events) {
                                        self->handleEvent(events);
                                    });
    if (!eventsRegistered_) {
        handleClose();
        return;
    }
    if (connectionCallback_) {
        connectionCallback_(shared_from_this());
    }
}

void TcpConnection::send(const void* data, std::size_t length) {
    if (length == 0) {
        return;
    }
    std::string copy(static_cast<const char*>(data), length);
    auto self = shared_from_this();
    loop_.runInLoop([self, data = std::move(copy)]() mutable { self->sendInLoop(std::move(data)); });
}

void TcpConnection::send(Buffer* data) {
    if (data == nullptr || data->readableBytes() == 0) {
        return;
    }
    send(data->peek(), data->readableBytes());
    data->retrieveAll();
}

void TcpConnection::sendInLoop(std::string data) {
    if (state_.load() != State::Connected) {
        return;
    }

    if (output_.readableBytes() == 0 && (events_ & EPOLLOUT) == 0) { // 输出队列无积压且当前未监听 EPOLLOUT
        // 只有没有旧数据积压时才直接发送新数据，避免新数据越过旧数据。
        const ssize_t written = ::send(socket_.fd(), data.data(), data.size(), MSG_NOSIGNAL);
        if (written >= 0) {
            const auto count = static_cast<std::size_t>(written);
            if (count == data.size()) { // 所有字节均已交给内核，不代表对端已经收到
                if (writeCompleteCallback_) {
                    writeCompleteCallback_(shared_from_this());
                }
                return;
            }
            data.erase(0, count); // 删除已发送的部分
        } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            LOG_ERROR("send fd=%d failed: %s", socket_.fd(), std::strerror(errno));
            handleClose();
            return;
        }
    }

    const std::size_t oldSize = output_.readableBytes();
    output_.append(data); // 将尚未发送的字节追加到输出队列
    events_ |= EPOLLOUT; // 开始监听可写事件
    updateEvents();
    if (!highWaterNotified_ && oldSize < highWaterMark_ &&
        output_.readableBytes() >= highWaterMark_ && highWaterMarkCallback_) {
        // 仅在积压量首次达到高水位时通知，避免持续高于阈值时反复回调。
        highWaterNotified_ = true;
        highWaterMarkCallback_(shared_from_this(), output_.readableBytes());
    }
}

// 请求优雅关闭：先排空输出队列，再半关闭写方向
void TcpConnection::shutdown() {
    auto self = shared_from_this();
    loop_.runInLoop([self] { self->shutdownInLoop(); });
}

void TcpConnection::shutdownInLoop() {
    if (state_.load() != State::Connected) { // 仅 Connected 状态可以发起关闭流程
        return;
    }
    shutdownAfterWrite_ = true;
    if (output_.readableBytes() == 0) { // 输出队列无积压数据
        state_.store(State::Disconnecting);
        ::shutdown(socket_.fd(), SHUT_WR);
    }
}

void TcpConnection::forceClose() {
    auto self = shared_from_this(); // 获取共享当前对象所有权的 shared_ptr，复用已有控制块
    loop_.runInLoop([self] { self->forceCloseInLoop(); });
}

void TcpConnection::forceCloseInLoop() {
    handleClose();
}

void TcpConnection::handleEvent(std::uint32_t revents) {
    if ((revents & EPOLLERR) != 0) { // 错误情况
        int error = 0;
        socklen_t length = sizeof(error);
        ::getsockopt(socket_.fd(), SOL_SOCKET, SO_ERROR, &error, &length);
        LOG_WARN("TCP fd=%d event error: %s", socket_.fd(), std::strerror(error));
        handleClose();
        return;
    }
    if ((revents & (EPOLLIN | EPOLLRDHUP)) != 0) { // fd 可读或对端关闭写方向；半关闭后仍需读取剩余数据
        handleRead();
    }
    if (state_.load() == State::Disconnected) {
        return;
    }
    if ((revents & EPOLLOUT) != 0) { // fd可写
        handleWrite();
    }
    if ((revents & EPOLLHUP) != 0 && (revents & EPOLLIN) == 0) { // 报告挂断且未同时报告可读事件
        handleClose();
    }
}

void TcpConnection::handleRead() {
    char bytes[65536]; // 单次最多读取 65536 字节
    const ssize_t count = ::recv(socket_.fd(), bytes, sizeof(bytes), 0);
    if (count > 0) {
        input_.append(bytes, static_cast<std::size_t>(count));
        if (messageCallback_) {
            // 协议回调只消费完整报文；不完整报文可继续留在 input_ 中，
            // 等待下一次 EPOLLIN 后再解析。
            messageCallback_(shared_from_this(), &input_);
        }
        return;
    }
    if (count == 0) {
        LOG_DEBUG("TCP peer closed fd=%d", socket_.fd());
    } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
        LOG_WARN("recv fd=%d failed: %s", socket_.fd(), std::strerror(errno));
    } else {
        return;
    }
    handleClose();
}

void TcpConnection::handleWrite() {
    while (output_.readableBytes() > 0) {
        const ssize_t written = ::send(socket_.fd(), output_.peek(), output_.readableBytes(), MSG_NOSIGNAL);
        if (written > 0) {
            output_.retrieve(static_cast<std::size_t>(written));
            continue;
        }
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) { // 暂时无法写入，等待下一次 EPOLLOUT
            return;
        }
        LOG_WARN("write fd=%d failed: %s", socket_.fd(), std::strerror(errno));
        handleClose();
        return;
    }

    // 输出队列已清空，所有字节均已交给内核
    events_ &= ~static_cast<std::uint32_t>(EPOLLOUT); // 取消可写事件监听，避免空转
    updateEvents();
    if (output_.readableBytes() < highWaterMark_) {
        highWaterNotified_ = false; // 重置高水位通知状态状态
    }
    if (writeCompleteCallback_) {
        writeCompleteCallback_(shared_from_this());
    }
    if (shutdownAfterWrite_) {
        state_.store(State::Disconnecting);
        ::shutdown(socket_.fd(), SHUT_WR); // 半关闭写方向，此时fd仍有效
    }
}

void TcpConnection::handleClose() {
    if (state_.load() == State::Disconnected && !eventsRegistered_) {
        return;
    }
    state_.store(State::Disconnected);
    if (eventsRegistered_) {
        loop_.removeFd(socket_.fd());
        eventsRegistered_ = false;
    }
    auto self = shared_from_this();
    if (connectionCallback_) { // 通知上层连接已断开
        connectionCallback_(self);
    }
    if (closeCallback_) { // 通知拥有者清理连接引用
        closeCallback_(self);
    }
}

void TcpConnection::updateEvents() {
    if (eventsRegistered_) {
        loop_.updateFd(socket_.fd(), events_);
    }
}

void TcpConnection::setHighWaterMarkCallback(HighWaterMarkCallback callback, std::size_t mark) {
    // 设置高水位回调及对应的输出队列阈值
    highWaterMarkCallback_ = std::move(callback);
    highWaterMark_ = mark;
}

} // namespace diagnet
