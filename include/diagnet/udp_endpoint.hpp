#pragma once

#include "diagnet/event_loop.hpp"
#include "diagnet/socket.hpp"

#include <cstdint>
#include <functional>
#include <string>

namespace diagnet {

struct Datagram {
    std::string data;
    std::string peerIp;
    std::uint16_t peerPort{0};
};

class UdpEndpoint {
public:
    using DatagramCallback = std::function<void(const Datagram&)>;

    UdpEndpoint(EventLoop& loop, std::string bindIp, std::uint16_t port);

    void start();
    void stop();
    void sendTo(const void* data, std::size_t length, const std::string& ip, std::uint16_t port);
    void sendTo(const std::string& data, const std::string& ip, std::uint16_t port) {
        sendTo(data.data(), data.size(), ip, port);
    }

    // M5 的 SOME/IP-SD 将使用组播；普通 UDP 单播无需加入组播组。
    bool joinMulticast(const std::string& groupIp, const std::string& interfaceIp = "0.0.0.0");
    bool enableBroadcast(bool enabled);
    std::uint16_t localPort() const { return localPort_; }
    void setDatagramCallback(DatagramCallback callback) { callback_ = std::move(callback); }

private:
    void startInLoop();
    void stopInLoop();
    void handleRead();

    EventLoop& loop_;
    std::string bindIp_;
    std::uint16_t requestedPort_;
    std::uint16_t localPort_{0};
    Socket socket_;
    bool running_{false};
    DatagramCallback callback_;
};

} // namespace diagnet
