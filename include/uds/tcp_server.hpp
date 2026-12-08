#pragma once

#include "diagnet/tcp_server.hpp"
#include "uds/frame_codec.hpp"
#include "uds/server.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>

namespace uds {

class UdsTcpServer {
public:
    UdsTcpServer(diagnet::EventLoop& loop, DidStore& dids, DtcStore& dtcs,
                 std::string bindIp, std::uint16_t port, ServerConfig config = {},
                 std::size_t maxConnections = 8, SecurityAccess::SeedGenerator seedGenerator = {},
                 FlashMemory* flash = nullptr);

    void start();
    void stop();
    std::uint16_t localPort() const { return transport_.localPort(); }
    std::size_t connectionCount() const { return peers_.size(); }

private:
    // 每个TCP连接对应的一份UDS会话状态
    struct Peer {
        // 
        Peer(diagnet::TcpConnectionPtr connectionValue, DidStore& dids, DtcStore& dtcs,
             const ServerConfig& config, SecurityAccess::SeedGenerator generator, FlashMemory* flash)
            : connection(std::move(connectionValue)),
              server(dids, dtcs, config, std::move(generator), flash) {}

        diagnet::TcpConnectionPtr connection; // 连接本身
        DirectTcpFrameDecoder decoder; // 处理TCP的粘包/半包
        UdsServer server; // 每个连接一份：会话、安全访问、DID/DTC状态
    };

    void onConnection(const diagnet::TcpConnectionPtr& connection);
    void onMessage(const diagnet::TcpConnectionPtr& connection, diagnet::Buffer* input);

    diagnet::EventLoop& loop_;
    DidStore& dids_;
    DtcStore& dtcs_;
    ServerConfig config_;
    std::size_t maxConnections_;
    SecurityAccess::SeedGenerator seedGenerator_;
    FlashMemory* flash_{nullptr};
    diagnet::TcpServer transport_;
    std::unordered_map<int, std::unique_ptr<Peer>> peers_;
    diagnet::TimerId housekeepingTimer_{0};
};

} // namespace uds
