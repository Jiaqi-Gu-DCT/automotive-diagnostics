#pragma once

#include "diagnet/event_loop.hpp"
#include "diagnet/socket.hpp"
#include "isotp/codec.hpp"

#include <cstdint>
#include <deque>
#include <functional>
#include <string>

namespace isotp {

// Non-blocking CAN_RAW channel. Only the configured classic 11-bit RX ID is
// accepted; transmitted frames always use eight bytes (zero padded).
class SocketCanChannel {
public:
    using ReceiveCallback = std::function<void(const CanFrame&)>;
    using ErrorCallback = std::function<void(const std::string&)>;

    explicit SocketCanChannel(diagnet::EventLoop& loop);
    ~SocketCanChannel();

    bool open(const std::string& interface, std::uint32_t rxId);
    void close();
    bool send(const CanFrame& frame);
    bool ready() const { return socket_.valid(); }
    const std::string& lastError() const { return lastError_; }

    void setReceiveCallback(ReceiveCallback callback) { receiveCallback_ = std::move(callback); }
    void setErrorCallback(ErrorCallback callback) { errorCallback_ = std::move(callback); }

private:
    void handleEvent(std::uint32_t events);
    void handleRead();
    void handleWrite();
    void updateEvents();
    void fail(const std::string& message);

    diagnet::EventLoop& loop_;
    diagnet::Socket socket_;
    bool eventsRegistered_{false}; // 当前fd是否已经加入了EventLoop
    std::deque<CanFrame> output_; // CAN发送的等待队列（deque先进先出），不能阻塞EventLoop，可以先将帧放入队列
    ReceiveCallback receiveCallback_; // 收到一张合法帧
    ErrorCallback errorCallback_; // CAN socket发生不可恢复错误
    std::string lastError_; // 保存最近错误的文本，可供继续查询
};

} // namespace isotp
