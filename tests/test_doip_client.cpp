#include "diagnet/tcp_server.hpp"
#include "doip/client.hpp"

#include <gtest/gtest.h>

namespace {

class FakeServer {
public:
    explicit FakeServer(diagnet::EventLoop& loop) : loop_(loop), transport_(loop, "127.0.0.1", 0) {
        transport_.setConnectionCallback([this](const diagnet::TcpConnectionPtr& connection) {
            if (connection->connected()) connection_ = connection;
        });
        transport_.setMessageCallback([this](const diagnet::TcpConnectionPtr&, diagnet::Buffer* input) {
            std::vector<doip::Message> messages;
            if (decoder_.push(*input, messages) != doip::DecodeError::None) return;
            for (const auto& message : messages) handle(message);
        });
        transport_.start();
    }

    std::uint16_t port() const { return transport_.localPort(); }

    void sendAliveCheck() {
        const auto bytes = doip::encode(doip::PayloadType::AliveCheckRequest);
        connection_->send(bytes.data(), bytes.size());
    }

    bool rejectRouting{false};
    bool rejectDiagnostic{false};
    bool aliveResponseReceived{false};
    int responseDelayMs{0};
    std::uint16_t lastTarget{0};

private:
    void handle(const doip::Message& message) {
        if (message.header.payloadType == doip::PayloadType::RoutingActivationRequest) {
            const std::uint16_t tester = uds::readU16(message.payload.data());
            uds::Bytes payload;
            uds::appendU16(payload, tester);
            uds::appendU16(payload, 0x0000);
            payload.push_back(rejectRouting ? 0x00 : 0x10);
            payload.insert(payload.end(), 4, 0);
            send(doip::encode(doip::PayloadType::RoutingActivationResponse, payload));
            return;
        }
        if (message.header.payloadType == doip::PayloadType::AliveCheckResponse) {
            aliveResponseReceived = message.payload.size() == 2 &&
                                    uds::readU16(message.payload.data()) == 0x0E80;
            return;
        }
        std::uint16_t source = 0;
        uds::Bytes request;
        if (!doip::decodeDiagnostic(message, source, lastTarget, request)) return;
        if (rejectDiagnostic) {
            send(doip::makeDiagnosticAck(doip::PayloadType::DiagnosticNegativeAck,
                                         lastTarget, source, 0x03, request));
            return;
        }
        send(doip::makeDiagnosticAck(doip::PayloadType::DiagnosticPositiveAck,
                                     lastTarget, source, 0x00, request));
        uds::Bytes response;
        if (!request.empty() && request[0] == 0x10 && request.size() >= 2) {
            response = {0x50, request[1], 0x00, 0x14, 0x00, 0x32}; // P2=20ms, P2*=50ms
        } else if (!request.empty() && request[0] == 0x36 && request.size() >= 2) {
            response = {0x76, request[1]};
        } else {
            response = {0x62, 0xF1, 0x90, 'O', 'K'};
        }
        if (responseDelayMs > 0) {
            const auto target = lastTarget;
            loop_.runAfter(std::chrono::milliseconds(responseDelayMs),
                           [this, target, source, response] {
                               send(doip::encodeDiagnostic(target, source, response));
                           });
        } else {
            send(doip::encodeDiagnostic(lastTarget, source, response));
        }
    }

    void send(const uds::Bytes& bytes) { connection_->send(bytes.data(), bytes.size()); }

    diagnet::EventLoop& loop_;
    diagnet::TcpServer transport_;
    diagnet::TcpConnectionPtr connection_;
    doip::Decoder decoder_;
};

TEST(DoipClient, ActivatesRoutingAndMatchesDiagnosticResponse) {
    diagnet::EventLoop loop;
    FakeServer server(loop);
    doip::Client client(loop);
    doip::ClientResult result;
    client.setConnectCallback([&](bool ok, const std::string& error) {
        ASSERT_TRUE(ok) << error;
        client.request(0x0002, {0x22, 0xF1, 0x90}, [&](const doip::ClientResult& value) {
            result = value;
            loop.quit();
        });
    });
    client.connect("127.0.0.1", server.port());
    loop.runAfter(std::chrono::milliseconds(200), [&] { loop.quit(); });
    loop.loop();
    EXPECT_TRUE(result.positive()) << result.message;
    EXPECT_EQ(server.lastTarget, 0x0002);
    EXPECT_EQ(result.response, (uds::Bytes{0x62, 0xF1, 0x90, 'O', 'K'}));
}

TEST(DoipClient, ReturnsDiagnosticNackSeparatelyFromUdsResponse) {
    diagnet::EventLoop loop;
    FakeServer server(loop);
    server.rejectDiagnostic = true;
    doip::Client client(loop);
    doip::ClientResult result;
    client.setConnectCallback([&](bool ok, const std::string&) {
        ASSERT_TRUE(ok);
        client.request(0x0003, {0x22, 0xF1, 0x90}, [&](const doip::ClientResult& value) {
            result = value;
            loop.quit();
        });
    });
    client.connect("127.0.0.1", server.port());
    loop.runAfter(std::chrono::milliseconds(200), [&] { loop.quit(); });
    loop.loop();
    EXPECT_EQ(result.error, doip::ClientError::DiagnosticNack);
    EXPECT_TRUE(result.response.empty());
}

TEST(DoipClient, AnswersAliveCheckWithTesterAddress) {
    diagnet::EventLoop loop;
    FakeServer server(loop);
    doip::Client client(loop);
    client.setConnectCallback([&](bool ok, const std::string&) {
        ASSERT_TRUE(ok);
        server.sendAliveCheck();
    });
    client.connect("127.0.0.1", server.port());
    loop.runAfter(std::chrono::milliseconds(50), [&] { loop.quit(); });
    loop.loop();
    EXPECT_TRUE(server.aliveResponseReceived);
}

TEST(DoipClient, KeepsTransportBudgetOutsideEcuP2) {
    diagnet::EventLoop loop;
    FakeServer server(loop);
    doip::Client client(loop);
    doip::ClientResult result;
    client.setConnectCallback([&](bool ok, const std::string& error) {
        ASSERT_TRUE(ok) << error;
        client.request(0x0002, {0x10, 0x03}, [&](const doip::ClientResult& session) {
            ASSERT_TRUE(session.positive()) << session.message;
            server.responseDelayMs = 100; // 大于服务端P2=20ms，小于完整链路预算。
            client.request(0x0002, {0x36, 0x01, 0xAA}, [&](const doip::ClientResult& value) {
                result = value;
                loop.quit();
            });
        });
    });
    client.connect("127.0.0.1", server.port());
    loop.runAfter(std::chrono::milliseconds(500), [&] { loop.quit(); });
    loop.loop();
    EXPECT_TRUE(result.positive()) << result.message;
    EXPECT_EQ(result.response, (uds::Bytes{0x76, 0x01}));
}

TEST(DoipClient, ReportsRoutingActivationRejection) {
    diagnet::EventLoop loop;
    FakeServer server(loop);
    server.rejectRouting = true;
    doip::Client client(loop);
    bool connected = true;
    std::string error;
    client.setConnectCallback([&](bool ok, const std::string& message) {
        connected = ok;
        error = message;
        loop.quit();
    });
    client.connect("127.0.0.1", server.port());
    loop.runAfter(std::chrono::milliseconds(200), [&] { loop.quit(); });
    loop.loop();
    EXPECT_FALSE(connected);
    EXPECT_FALSE(client.connected());
    EXPECT_NE(error.find("rejected"), std::string::npos);
}

} // namespace
