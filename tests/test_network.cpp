#include "diagnet/tcp_client.hpp"
#include "diagnet/tcp_server.hpp"
#include "diagnet/udp_endpoint.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <string>

using namespace std::chrono_literals;

TEST(Network, TcpEchoLargePayload) {
    diagnet::EventLoop loop;
    diagnet::TcpServer server(loop, "127.0.0.1", 0);
    diagnet::TcpClient client(loop);
    std::string payload(256 * 1024, '\0');
    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<char>(i % 251);
    }
    std::string received;
    std::string error;
    bool connected = false;
    bool watchdogFired = false;

    server.setMessageCallback([](const diagnet::TcpConnectionPtr& connection, diagnet::Buffer* input) {
        connection->send(input);
    });
    client.setConnectionCallback([&](const diagnet::TcpConnectionPtr& connection) {
        if (connection->connected()) {
            connected = true;
            connection->send(payload);
        }
    });
    client.setMessageCallback([&](const diagnet::TcpConnectionPtr&, diagnet::Buffer* input) {
        received.append(input->peek(), input->readableBytes());
        input->retrieveAll();
        if (received.size() == payload.size()) {
            server.stop();
            client.disconnect();
            loop.quit();
        }
    });
    client.setErrorCallback([&](const std::string& message) {
        error = message;
        server.stop();
        client.disconnect();
        loop.quit();
    });

    server.start();
    ASSERT_NE(server.localPort(), 0);
    client.connect("127.0.0.1", server.localPort());
    loop.runAfter(5s, [&] {
        watchdogFired = true;
        server.stop();
        client.disconnect();
        loop.quit();
    });
    loop.loop();

    EXPECT_FALSE(watchdogFired);
    EXPECT_TRUE(error.empty()) << error;
    EXPECT_TRUE(connected);
    EXPECT_EQ(received.size(), payload.size());
    EXPECT_EQ(received, payload);
}

TEST(Network, UdpEchoDatagram) {
    diagnet::EventLoop loop;
    diagnet::UdpEndpoint server(loop, "127.0.0.1", 0);
    diagnet::UdpEndpoint client(loop, "127.0.0.1", 0);
    const std::string payload("DoIP/SOME-IP transport base\0with-binary", 39);
    std::string received;
    bool watchdogFired = false;

    server.setDatagramCallback([&](const diagnet::Datagram& datagram) {
        server.sendTo(datagram.data, datagram.peerIp, datagram.peerPort);
    });
    client.setDatagramCallback([&](const diagnet::Datagram& datagram) {
        received = datagram.data;
        server.stop();
        client.stop();
        loop.quit();
    });
    server.start();
    client.start();
    ASSERT_NE(server.localPort(), 0);
    ASSERT_NE(client.localPort(), 0);
    client.sendTo(payload, "127.0.0.1", server.localPort());
    loop.runAfter(3s, [&] {
        watchdogFired = true;
        server.stop();
        client.stop();
        loop.quit();
    });
    loop.loop();

    EXPECT_FALSE(watchdogFired);
    EXPECT_EQ(received, payload);
}
