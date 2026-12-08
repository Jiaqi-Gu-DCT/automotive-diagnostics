#include "uds/tcp_server.hpp"

#include "diagnet/logger.hpp"

// 将UdsServer接入M1网络
// 负责网络连接、分帧和定时巡检

namespace uds {

UdsTcpServer::UdsTcpServer(diagnet::EventLoop& loop, DidStore& dids, DtcStore& dtcs,
                           std::string bindIp, std::uint16_t port, ServerConfig config,
                           std::size_t maxConnections, SecurityAccess::SeedGenerator seedGenerator,
                           FlashMemory* flash)
    : loop_(loop), dids_(dids), dtcs_(dtcs), config_(config), maxConnections_(maxConnections),
      seedGenerator_(std::move(seedGenerator)), flash_(flash),
      transport_(loop, std::move(bindIp), port) {
    transport_.setConnectionCallback([this](const diagnet::TcpConnectionPtr& connection) {
        onConnection(connection);
    });
    transport_.setMessageCallback([this](const diagnet::TcpConnectionPtr& connection, diagnet::Buffer* input) {
        onMessage(connection, input);
    });
}

void UdsTcpServer::start() {
    transport_.start();
    if (transport_.localPort() == 0) { // 启动失败了
        return;
    }

    // 100ms周期定时器
    housekeepingTimer_ = loop_.runEvery(std::chrono::milliseconds(100), [this] {
        const auto now = std::chrono::steady_clock::now();
        for (auto& item : peers_) { // 遍历所有Peer检查
            item.second->server.onTick(now); // 检查这个连接是否S3超时
        }
    });
}

void UdsTcpServer::stop() {
    if (housekeepingTimer_ != 0) {
        // 先停定时器
        loop_.cancelTimer(housekeepingTimer_);
        housekeepingTimer_ = 0;
    }
    // 再停传输
    transport_.stop();
    // 清楚peers
    peers_.clear();
}

void UdsTcpServer::onConnection(const diagnet::TcpConnectionPtr& connection) {
    if (!connection->connected()) { // 连接关闭状态
        peers_.erase(connection->fd()); // 移除对应的Peer
        LOG_INFO("UDS peer disconnected fd=%d", connection->fd());
        return;
    }

    // 新连接建立
    if (peers_.size() >= maxConnections_) { // 限流
        LOG_WARN("UDS connection limit reached; rejecting fd=%d", connection->fd());
        connection->forceClose();
        return; // 不会创建Peer
    }

    // 创建Peer，每一个连接一份独立的UdsServer
    peers_[connection->fd()] = std::make_unique<Peer>(connection, dids_, dtcs_, config_,
                                                       seedGenerator_, flash_);
    LOG_INFO("UDS peer connected fd=%d", connection->fd());
}

void UdsTcpServer::onMessage(const diagnet::TcpConnectionPtr& connection, diagnet::Buffer* input) {
    const auto it = peers_.find(connection->fd());
    if (it == peers_.end()) {
        return;
    }
    Peer* peer = it->second.get();
    std::vector<Bytes> frames;
    // 输入：M1的接收Buffer；输出：本次拆出的所有完整UDS帧 
    const FrameError error = peer->decoder.push(*input, frames);
    if (error != FrameError::None) {
        // 拆帧错误则直接断连（帧层面无法补救，应用层错误尚可回NRC）
        LOG_WARN("Closing UDS peer fd=%d after framing error %d", connection->fd(), static_cast<int>(error));
        connection->forceClose();
        return;
    }

    // 逐帧处理
    // 每个响应单独send，一个TCP数据包可能包含多个UDS请求，逐个处理逐个响应
    for (const Bytes& request : frames) {
        // 记录原始请求字节
        LOG_DEBUG("UDS request fd=%d: %s", connection->fd(), hexString(request).c_str());
        // 同步执行UDS状态机，返回响应Bytes
        const Bytes response = peer->server.handleRequest(request);
        if (!response.empty()) { 
            LOG_DEBUG("UDS response fd=%d: %s", connection->fd(), hexString(response).c_str());
            const Bytes frame = encodeDirectTcpFrame(response); // 添加4字节长度头，变为TCP帧
            connection->send(frame.data(), frame.size()); // 发送，异步写
        }
        // 空响应则不发
    }
}

} // namespace uds
