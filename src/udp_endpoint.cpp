#include "diagnet/udp_endpoint.hpp"

#include "diagnet/logger.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <sys/socket.h>

namespace diagnet {

UdpEndpoint::UdpEndpoint(EventLoop& loop, std::string bindIp, std::uint16_t port)
    : loop_(loop), bindIp_(std::move(bindIp)), requestedPort_(port) {}

void UdpEndpoint::start() {
    if (running_) {
        return;
    }
    socket_ = Socket::createUdp();
    if (!socket_.valid() || !setReuseAddress(socket_.fd(), true) ||
        !bindIpv4(socket_.fd(), bindIp_, requestedPort_)) {
        LOG_ERROR("UDP bind failed on %s:%u: %s", bindIp_.c_str(), requestedPort_, std::strerror(errno));
        socket_.reset();
        return;
    }
    localPort_ = diagnet::localPort(socket_.fd());
    running_ = true;
    loop_.runInLoop([this] { startInLoop(); });
}

void UdpEndpoint::startInLoop() {
    if (!running_ || !socket_.valid()) {
        return;
    }
    loop_.addFd(socket_.fd(), EPOLLIN, [this](std::uint32_t) { handleRead(); });
    LOG_INFO("UDP endpoint listening on %s:%u", bindIp_.c_str(), localPort_);
}

void UdpEndpoint::stop() {
    loop_.runInLoop([this] { stopInLoop(); });
}

void UdpEndpoint::stopInLoop() {
    if (socket_.valid()) {
        loop_.removeFd(socket_.fd());
        socket_.reset();
    }
    running_ = false;
}

void UdpEndpoint::sendTo(const void* data, std::size_t length, const std::string& ip,
                         std::uint16_t port) {
    std::string copy(static_cast<const char*>(data), length);
    loop_.runInLoop([this, data = std::move(copy), ip, port] {
        if (!running_ || !socket_.valid()) {
            return;
        }
        const sockaddr_in peer = makeIpv4Address(ip, port);
        const ssize_t sent = ::sendto(socket_.fd(), data.data(), data.size(), MSG_NOSIGNAL,
                                      reinterpret_cast<const sockaddr*>(&peer), sizeof(peer));
        if (sent < 0 || static_cast<std::size_t>(sent) != data.size()) {
            LOG_WARN("UDP sendto %s:%u failed: %s", ip.c_str(), port, std::strerror(errno));
        }
    });
}

void UdpEndpoint::handleRead() {
    // 单次事件最多处理 64 个数据报，避免 UDP 繁忙时 TCP 和定时器长期得不到执行。
    for (int i = 0; i < 64; ++i) {
        char bytes[65536];
        sockaddr_in peer{};
        socklen_t length = sizeof(peer);
        const ssize_t count = ::recvfrom(socket_.fd(), bytes, sizeof(bytes), 0,
                                         reinterpret_cast<sockaddr*>(&peer), &length);
        if (count < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                LOG_WARN("UDP recvfrom failed: %s", std::strerror(errno));
            }
            return;
        }
        if (callback_) {
            callback_(Datagram{std::string(bytes, static_cast<std::size_t>(count)),
                               ipv4ToString(peer), networkPort(peer)});
        }
        // 回调中允许调用 stop()；每次回调后检查状态，避免继续读取已关闭的 fd。
        if (!running_ || !socket_.valid()) {
            return;
        }
    }
}

bool UdpEndpoint::joinMulticast(const std::string& groupIp, const std::string& interfaceIp) {
    if (!socket_.valid()) {
        return false;
    }
    ip_mreq membership{};
    if (::inet_pton(AF_INET, groupIp.c_str(), &membership.imr_multiaddr) != 1 ||
        ::inet_pton(AF_INET, interfaceIp.c_str(), &membership.imr_interface) != 1) {
        return false;
    }
    return ::setsockopt(socket_.fd(), IPPROTO_IP, IP_ADD_MEMBERSHIP, &membership,
                        sizeof(membership)) == 0;
}

bool UdpEndpoint::enableBroadcast(bool enabled) {
    if (!socket_.valid()) {
        return false;
    }
    const int value = enabled ? 1 : 0;
    return ::setsockopt(socket_.fd(), SOL_SOCKET, SO_BROADCAST, &value, sizeof(value)) == 0;
}

} // namespace diagnet
