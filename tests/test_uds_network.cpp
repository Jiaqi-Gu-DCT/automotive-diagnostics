#include "uds/tcp_client.hpp"
#include "uds/tcp_server.hpp"

#include <gtest/gtest.h>

namespace uds {
namespace {

TEST(DirectTcpFrameTest, HandlesPartialCoalescedAndInvalidFrames) {
    DirectTcpFrameDecoder decoder;
    diagnet::Buffer input;
    const Bytes first = encodeDirectTcpFrame({0x22, 0xF1, 0x90});
    const Bytes second = encodeDirectTcpFrame({0x3E, 0x00});
    std::vector<Bytes> frames;

    input.append(first.data(), 2);
    EXPECT_EQ(decoder.push(input, frames), FrameError::None);
    EXPECT_TRUE(frames.empty());
    input.append(first.data() + 2, first.size() - 2);
    input.append(second.data(), second.size());
    EXPECT_EQ(decoder.push(input, frames), FrameError::None);
    ASSERT_EQ(frames.size(), 2U);
    EXPECT_EQ(frames[0], Bytes({0x22, 0xF1, 0x90}));
    EXPECT_EQ(frames[1], Bytes({0x3E, 0x00}));
    EXPECT_EQ(input.readableBytes(), 0U);

    const Bytes oversized{0x00, 0x00, 0x10, 0x00};
    input.append(oversized.data(), oversized.size());
    EXPECT_EQ(decoder.push(input, frames), FrameError::OversizedPayload);
    EXPECT_EQ(input.readableBytes(), 0U);
}

TEST(UdsTcpIntegrationTest, RunsSessionDidAndQuietTesterPresentOverM1) {
    diagnet::EventLoop loop;
    DidStore dids;
    DtcStore dtcs;
    const std::string vin = "LSVAU2180N2000001";
    dids.registerDid(0xF190, Bytes(vin.begin(), vin.end()), true, validVin);
    ServerConfig config;
    UdsTcpServer server(loop, dids, dtcs, "127.0.0.1", 0, config, 4,
                        [] { return 0x12345678U; });
    server.start();
    ASSERT_NE(server.localPort(), 0);

    UdsTcpClient client(loop);
    std::vector<ClientResult> results;
    bool connected = false;
    bool finishing = false;
    client.setConnectCallback([&](bool ok, const std::string&) {
        connected = ok;
        ASSERT_TRUE(ok);
        client.request({0x10, 0x03}, [&](const ClientResult& result) { results.push_back(result); });
        client.request({0x22, 0xF1, 0x90}, [&](const ClientResult& result) { results.push_back(result); });
        client.request({0x3E, 0x80}, [&](const ClientResult& result) { results.push_back(result); });
    });
    client.setIdleCallback([&] {
        if (results.size() == 3 && !finishing) {
            finishing = true;
            client.disconnect();
            server.stop();
            loop.quit();
        }
    });
    client.connect("127.0.0.1", server.localPort());
    loop.runAfter(std::chrono::milliseconds(3000), [&] {
        ADD_FAILURE() << "integration test timed out";
        server.stop();
        loop.quit();
    });
    loop.loop();

    ASSERT_TRUE(connected);
    ASSERT_EQ(results.size(), 3U);
    ASSERT_TRUE(results[0].positive());
    EXPECT_EQ(results[0].response[0], 0x50);
    ASSERT_TRUE(results[1].positive());
    ASSERT_EQ(results[1].response.size(), 20U);
    EXPECT_EQ(Bytes(results[1].response.begin() + 3, results[1].response.end()),
              Bytes(vin.begin(), vin.end()));
    EXPECT_TRUE(results[2].transportOk());
    EXPECT_TRUE(results[2].response.empty());
}


TEST(UdsTcpIntegrationTest, ResponsePendingExtendsRequestToP2Star) {
    diagnet::EventLoop loop;
    diagnet::TcpServer transport(loop, "127.0.0.1", 0);
    DirectTcpFrameDecoder decoder;
    auto sendResponse = [](const diagnet::TcpConnectionPtr& connection, const Bytes& response) {
        const Bytes frame = encodeDirectTcpFrame(response);
        connection->send(frame.data(), frame.size());
    };
    transport.setMessageCallback([&](const diagnet::TcpConnectionPtr& connection, diagnet::Buffer* input) {
        std::vector<Bytes> requests;
        ASSERT_EQ(decoder.push(*input, requests), FrameError::None);
        for (const Bytes& request : requests) {
            if (request[0] == 0x10) {
                // P2=30 ms, P2*=50*10=500 ms.
                sendResponse(connection, {0x50, 0x03, 0x00, 0x1E, 0x00, 0x32});
            } else if (request[0] == 0x22) {
                sendResponse(connection, {0x7F, 0x22, 0x78});
                loop.runAfter(std::chrono::milliseconds(100), [connection, sendResponse] {
                    if (connection->connected()) {
                        sendResponse(connection, {0x62, 0xF1, 0x90, 'O', 'K'});
                    }
                });
            }
        }
    });
    transport.start();
    ASSERT_NE(transport.localPort(), 0);

    UdsTcpClient client(loop);
    std::vector<ClientResult> results;
    bool finishing = false;
    client.setConnectCallback([&](bool ok, const std::string&) {
        ASSERT_TRUE(ok);
        client.request({0x10, 0x03}, [&](const ClientResult& result) { results.push_back(result); });
        client.request({0x22, 0xF1, 0x90}, [&](const ClientResult& result) { results.push_back(result); });
    });
    client.setIdleCallback([&] {
        if (results.size() == 2 && !finishing) {
            finishing = true;
            client.disconnect();
            transport.stop();
            loop.quit();
        }
    });
    client.connect("127.0.0.1", transport.localPort());
    loop.runAfter(std::chrono::milliseconds(2000), [&] {
        ADD_FAILURE() << "ResponsePending test timed out";
        transport.stop();
        loop.quit();
    });
    loop.loop();

    ASSERT_EQ(results.size(), 2U);
    ASSERT_TRUE(results[0].positive());
    ASSERT_TRUE(results[1].positive());
    EXPECT_EQ(results[1].error, ClientError::None);
    EXPECT_EQ(results[1].response, Bytes({0x62, 0xF1, 0x90, 'O', 'K'}));
}

TEST(UdsTcpClientTest, RejectsRequestWhenNotConnected) {
    diagnet::EventLoop loop;
    UdsTcpClient client(loop);
    ClientResult result;
    client.request({0x22, 0xF1, 0x90}, [&](const ClientResult& value) { result = value; });
    EXPECT_EQ(result.error, ClientError::Disconnected);
}

} // namespace
} // namespace uds
