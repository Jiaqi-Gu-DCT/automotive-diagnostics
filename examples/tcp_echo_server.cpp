#include "diagnet/config.hpp"
#include "diagnet/event_loop.hpp"
#include "diagnet/logger.hpp"
#include "diagnet/tcp_server.hpp"

#include <cstdint>
#include <iostream>

int main(int argc, char** argv) {
    using namespace diagnet;
    std::string ip = "0.0.0.0";
    int port = 9000;
    if (argc == 2) {
        Config config;
        if (!config.load(argv[1])) {
            std::cerr << config.lastError() << '\n';
            return 1;
        }
        ip = config.getString("tcp_server", "ip", ip);
        port = config.getInt("tcp_server", "port", port);
        Logger::instance().setLevel(config.getBool("log", "debug", false) ? LogLevel::Debug : LogLevel::Info);
    }

    EventLoop loop;
    TcpServer server(loop, ip, static_cast<std::uint16_t>(port));
    server.setConnectionCallback([](const TcpConnectionPtr& connection) {
        LOG_INFO("TCP %s:%u %s", connection->peerIp().c_str(), connection->peerPort(),
                 connection->connected() ? "connected" : "disconnected");
    });
    server.setMessageCallback([](const TcpConnectionPtr& connection, Buffer* input) {
        connection->send(input); // M1 示例仅回显原始字节，不解析或划分应用层报文。
    });
    server.start();
    if (server.localPort() == 0) {
        return 1;
    }
    std::cout << "M1 TCP echo server listening on " << ip << ':' << server.localPort() << '\n';
    loop.loop();
    return 0;
}
