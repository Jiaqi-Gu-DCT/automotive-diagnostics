#include "diagnet/event_loop.hpp"
#include "diagnet/udp_endpoint.hpp"

#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>

namespace {
int runServer(const std::string& ip, std::uint16_t port) {
    diagnet::EventLoop loop;
    diagnet::UdpEndpoint endpoint(loop, ip, port);
    endpoint.setDatagramCallback([&](const diagnet::Datagram& datagram) {
        std::cout << "UDP from " << datagram.peerIp << ':' << datagram.peerPort << " -> "
                  << datagram.data << '\n';
        endpoint.sendTo(datagram.data, datagram.peerIp, datagram.peerPort);
    });
    endpoint.start();
    if (endpoint.localPort() == 0) {
        return 1;
    }
    std::cout << "M1 UDP echo server listening on " << ip << ':' << endpoint.localPort() << '\n';
    loop.loop();
    return 0;
}

int runClient(const std::string& serverIp, std::uint16_t serverPort, const std::string& message) {
    diagnet::EventLoop loop;
    diagnet::UdpEndpoint endpoint(loop, "0.0.0.0", 0);
    bool received = false;
    endpoint.setDatagramCallback([&](const diagnet::Datagram& datagram) {
        std::cout << "UDP echo: " << datagram.data << '\n';
        received = true;
        endpoint.stop();
        loop.quit();
    });
    endpoint.start();
    endpoint.sendTo(message, serverIp, serverPort);
    loop.runAfter(std::chrono::seconds(5), [&] {
        endpoint.stop();
        loop.quit();
    });
    loop.loop();
    return received ? 0 : 1;
}
} // namespace

int main(int argc, char** argv) {
    if (argc >= 3 && std::string(argv[1]) == "server") {
        return runServer(argv[2], static_cast<std::uint16_t>(std::stoi(argv[3])));
    }
    if (argc >= 4 && std::string(argv[1]) == "client") {
        const std::string message = argc >= 5 ? argv[4] : "hello over UDP";
        return runClient(argv[2], static_cast<std::uint16_t>(std::stoi(argv[3])), message);
    }
    std::cerr << "Usage:\n"
              << "  m1_udp_echo server <bind-ip> <port>\n"
              << "  m1_udp_echo client <server-ip> <port> [message]\n";
    return 2;
}
