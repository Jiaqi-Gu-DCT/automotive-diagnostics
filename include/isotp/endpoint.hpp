#pragma once

#include "isotp/socket_can.hpp"
#include "isotp/transport.hpp"

#include <cstdint>
#include <string>

namespace isotp {

class Endpoint {
public:
    Endpoint(diagnet::EventLoop& loop, std::uint32_t txId, std::uint32_t rxId,
             Config config = {});

    bool open(const std::string& interface);
    void close();
    bool send(const uds::Bytes& payload);
    bool ready() const { return channel_.ready(); }
    const std::string& lastError() const { return channel_.lastError(); }

    void setReceiveCallback(Transport::ReceiveCallback callback) {
        transport_.setReceiveCallback(std::move(callback));
    }
    void setTxCompleteCallback(Transport::TxCompleteCallback callback) {
        transport_.setTxCompleteCallback(std::move(callback));
    }
    void setErrorCallback(Transport::ErrorCallback callback) {
        transport_.setErrorCallback(std::move(callback));
    }

private:
    diagnet::EventLoop& loop_; // CAN工作线程的EventLoop
    std::uint32_t txId_; // 本端发送CAN帧时使用的ID
    std::uint32_t rxId_; // 本端希望接收的CAN ID
    SocketCanChannel channel_; // 负责底层
    Transport transport_; // 负责ISO-TP
};

} // namespace isotp
