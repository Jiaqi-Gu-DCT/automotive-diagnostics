#include "diagnet/event_loop.hpp"
#include "diagnet/tcp_client.hpp"

#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>

int main(int argc, char** argv) {
    using namespace diagnet;
    if (argc < 3) {
        std::cerr << "Usage: m1_tcp_echo_client <server-ip> <port> [message]\n";
        return 2;
    }
    const std::string ip = argv[1];
    const auto port = static_cast<std::uint16_t>(std::stoi(argv[2]));
    const std::string message = argc >= 4 ? argv[3] : "hello from M1";
    bool received = false;

    EventLoop loop;
    TcpClient client(loop);
    client.setConnectionCallback([&](const TcpConnectionPtr& connection) {
        if (connection->connected()) {
            connection->send(message);
        }
    });
    client.setMessageCallback([&](const TcpConnectionPtr&, Buffer* input) {
        std::cout << "TCP echo: " << input->retrieveAllAsString() << '\n';
        received = true;
        client.disconnect();
        loop.quit();
    });
    client.setErrorCallback([&](const std::string& error) {
        std::cerr << "TCP connect error: " << error << '\n';
        loop.quit();
    });
    client.connect(ip, port);
    loop.runAfter(std::chrono::seconds(5), [&] {
        client.disconnect();
        loop.quit();
    });
    loop.loop();
    return received ? 0 : 1;
}
