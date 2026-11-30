#pragma once

#include "diagnet/buffer.hpp"
#include "diagnet/event_loop.hpp"
#include "diagnet/socket.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

// 以 EventLoop 为调度核心，以 Socket RAII 管理 fd，分别使用输入和输出缓冲区处理非阻塞收发，
// 以状态机管理连接生命周期，再通过回调把TCP字节流交给上层协议。

namespace diagnet {

class TcpConnection;
using TcpConnectionPtr = std::shared_ptr<TcpConnection>; 
using ConnectionCallback = std::function<void(const TcpConnectionPtr&)>;
using MessageCallback = std::function<void(const TcpConnectionPtr&, Buffer*)>;
using WriteCompleteCallback = std::function<void(const TcpConnectionPtr&)>; 
using HighWaterMarkCallback = std::function<void(const TcpConnectionPtr&, std::size_t)>; 

// 表示一条已建立的 TCP 连接。start/send/shutdown/forceClose 等操作可从其他线程调用，
// 会通过 runInLoop() 转到 EventLoop 线程后，再修改 socket 状态和缓冲区。
class TcpConnection : public std::enable_shared_from_this<TcpConnection> {
public:
    TcpConnection(EventLoop& loop, Socket socket, std::string peerIp, std::uint16_t peerPort);
    ~TcpConnection() = default;

    TcpConnection(const TcpConnection&) = delete;
    TcpConnection& operator=(const TcpConnection&) = delete;

    void start();
    void send(const void* data, std::size_t length);
    void send(const std::string& data) { send(data.data(), data.size()); }
    void send(Buffer* data);

    // 等待输出队列中的数据全部交给内核后，半关闭写方向。
    void shutdown();
    // 立即注销事件并进入断开状态，随后执行关闭回调；
    // fd 在连接对象销毁时由 Socket 自动关闭。
    void forceClose();

    int fd() const { return socket_.fd(); }
    bool connected() const { return state_.load() == State::Connected; }
    const std::string& peerIp() const { return peerIp_; }
    std::uint16_t peerPort() const { return peerPort_; }
    std::size_t pendingOutputBytes() const { return output_.readableBytes(); }

    void setConnectionCallback(ConnectionCallback callback) { connectionCallback_ = std::move(callback); }
    void setMessageCallback(MessageCallback callback) { messageCallback_ = std::move(callback); }
    void setWriteCompleteCallback(WriteCompleteCallback callback) { writeCompleteCallback_ = std::move(callback); }
    void setHighWaterMarkCallback(HighWaterMarkCallback callback, std::size_t mark);
    void setCloseCallback(ConnectionCallback callback) { closeCallback_ = std::move(callback); }

private:
    enum class State { Connecting, Connected, Disconnecting, Disconnected };

    void startInLoop();
    void sendInLoop(std::string data);
    void shutdownInLoop();
    void forceCloseInLoop();
    void handleEvent(std::uint32_t events);
    void handleRead();
    void handleWrite();
    void handleClose();
    void updateEvents();

    EventLoop& loop_;
    Socket socket_;
    std::string peerIp_;
    std::uint16_t peerPort_;
    std::atomic<State> state_{State::Connecting};
    bool eventsRegistered_{false};
    bool shutdownAfterWrite_{false};
    bool highWaterNotified_{false};
    std::uint32_t events_{EPOLLIN | EPOLLRDHUP};
    Buffer input_;
    Buffer output_;
    std::size_t highWaterMark_{64 * 1024 * 1024};
    ConnectionCallback connectionCallback_;
    MessageCallback messageCallback_;
    WriteCompleteCallback writeCompleteCallback_;
    HighWaterMarkCallback highWaterMarkCallback_;
    ConnectionCallback closeCallback_;
};

} // namespace diagnet
