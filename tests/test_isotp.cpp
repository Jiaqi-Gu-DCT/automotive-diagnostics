#include "isotp/transport.hpp"

#include <gtest/gtest.h>

#include <deque>
#include <utility>
#include <vector>

namespace {

TEST(IsoTpCodec, ClassicSingleFrame) {
    const auto frame = isotp::makeSingleFrame(0x7E0, {0x22, 0xF1, 0x90});
    ASSERT_EQ(frame.dlc, 8);
    EXPECT_EQ(frame.data[0], 0x03);
    EXPECT_EQ(frame.data[1], 0x22);
    EXPECT_EQ(frame.data[4], 0x00);
    const auto decoded = isotp::decode(frame);
    ASSERT_TRUE(decoded);
    EXPECT_EQ(decoded->type, isotp::PciType::SingleFrame);
    EXPECT_EQ(decoded->payloadLength, 3U);
    EXPECT_EQ(decoded->dataSize, 3U);
}

TEST(IsoTpCodec, FirstConsecutiveAndFlowControlFrames) {
    uds::Bytes payload(20, 0);
    for (std::size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<uds::Byte>(i);
    const auto ff = isotp::makeFirstFrame(0x7E0, payload);
    EXPECT_EQ(ff.data[0], 0x10);
    EXPECT_EQ(ff.data[1], 20);
    EXPECT_EQ(ff.data[2], 0);
    EXPECT_EQ(ff.data[7], 5);
    const auto cf = isotp::makeConsecutiveFrame(0x7E0, 1, payload.data() + 6, 7);
    EXPECT_EQ(cf.data[0], 0x21);
    EXPECT_EQ(cf.data[1], 6);
    const auto fc = isotp::makeFlowControl(0x7E8, isotp::FlowStatus::ContinueToSend, 8, 0xF1);
    EXPECT_EQ(fc.data[0], 0x30);
    EXPECT_EQ(fc.data[1], 8);
    EXPECT_EQ(fc.data[2], 0xF1);
    ASSERT_TRUE(isotp::decode(ff));
    ASSERT_TRUE(isotp::decode(cf));
    ASSERT_TRUE(isotp::decode(fc));
}

TEST(IsoTpCodec, StminUnitsAndReservedValues) {
    std::chrono::milliseconds delay;
    ASSERT_TRUE(isotp::stminToDelay(0x7F, delay));
    EXPECT_EQ(delay.count(), 127);
    ASSERT_TRUE(isotp::stminToDelay(0xF1, delay));
    EXPECT_EQ(delay.count(), 1); // round 100 us up, never below the minimum
    ASSERT_TRUE(isotp::stminToDelay(0xF9, delay));
    EXPECT_EQ(delay.count(), 1);
    EXPECT_FALSE(isotp::stminToDelay(0x80, delay));
    EXPECT_FALSE(isotp::stminToDelay(0xFA, delay));
}

class TransportPair {
public:
    TransportPair() : a(loop, configA(), [this](const isotp::CanFrame& frame) { enqueue(1, frame); }),
                      b(loop, configB(), [this](const isotp::CanFrame& frame) { enqueue(0, frame); }) {
        a.setReceiveCallback([this](const uds::Bytes& payload) { aReceived.push_back(payload); });
        b.setReceiveCallback([this](const uds::Bytes& payload) { bReceived.push_back(payload); });
        a.setTxCompleteCallback([this](isotp::Error error) { aTx = error; });
        b.setTxCompleteCallback([this](isotp::Error error) { bTx = error; });
        pump = loop.runEvery(std::chrono::milliseconds(1), [this] { deliverOne(); });
    }

    void enqueue(int destination, const isotp::CanFrame& frame) {
        wire.emplace_back(destination, frame);
        if (frame.data[0] >> 4 == 2) ++cfCount;
        if (frame.data[0] >> 4 == 3) ++fcCount;
    }

    void deliverOne() {
        if (wire.empty()) return;
        auto item = std::move(wire.front());
        wire.pop_front();
        if (item.first == 0) a.onFrame(item.second);
        else b.onFrame(item.second);
    }

    void runFor(int milliseconds) {
        loop.runAfter(std::chrono::milliseconds(milliseconds), [this] { loop.quit(); });
        loop.loop();
    }

    static isotp::Config configA() {
        isotp::Config config;
        config.rxBlockSize = 3;
        config.rxStmin = 0;
        config.flowControlTimeout = std::chrono::milliseconds(100);
        return config;
    }
    static isotp::Config configB() { return configA(); }

    diagnet::EventLoop loop;
    isotp::Transport a;
    isotp::Transport b;
    std::deque<std::pair<int, isotp::CanFrame>> wire;
    std::vector<uds::Bytes> aReceived;
    std::vector<uds::Bytes> bReceived;
    isotp::Error aTx{isotp::Error::None};
    isotp::Error bTx{isotp::Error::None};
    std::size_t cfCount{0};
    std::size_t fcCount{0};
    diagnet::TimerId pump{0};
};

TEST(IsoTpTransport, MultiFrameHonorsBlocksAndWrapsSequence) {
    TransportPair pair;
    uds::Bytes payload(200);
    for (std::size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<uds::Byte>(i & 0xFF);
    ASSERT_TRUE(pair.a.send(payload));
    pair.runFor(100);
    ASSERT_EQ(pair.bReceived.size(), 1U);
    EXPECT_EQ(pair.bReceived[0], payload);
    EXPECT_EQ(pair.aTx, isotp::Error::None);
    EXPECT_EQ(pair.cfCount, 28U);
    EXPECT_EQ(pair.fcCount, 10U); // initial FC plus one after each of nine full blocks
}

TEST(IsoTpTransport, TransfersInBothDirections) {
    TransportPair pair;
    ASSERT_TRUE(pair.a.send({0x22, 0xF1, 0x90}));
    pair.runFor(10);
    ASSERT_EQ(pair.bReceived.size(), 1U);
    ASSERT_TRUE(pair.b.send(uds::Bytes(40, 0x5A)));
    pair.runFor(50);
    ASSERT_EQ(pair.aReceived.size(), 1U);
    EXPECT_EQ(pair.aReceived[0], uds::Bytes(40, 0x5A));
}

TEST(IsoTpTransport, ReportsFlowControlTimeout) {
    diagnet::EventLoop loop;
    isotp::Config config;
    config.flowControlTimeout = std::chrono::milliseconds(20);
    isotp::Transport transport(loop, config, [](const isotp::CanFrame&) {});
    isotp::Error result = isotp::Error::None;
    transport.setTxCompleteCallback([&](isotp::Error error) { result = error; });
    ASSERT_TRUE(transport.send(uds::Bytes(20, 0x11)));
    loop.runAfter(std::chrono::milliseconds(50), [&] { loop.quit(); });
    loop.loop();
    EXPECT_EQ(result, isotp::Error::FlowControlTimeout);
    EXPECT_FALSE(transport.txBusy());
}

TEST(IsoTpTransport, RejectsWrongSequenceNumber) {
    diagnet::EventLoop loop;
    isotp::Transport receiver(loop, {}, [](const isotp::CanFrame&) {});
    isotp::Error error = isotp::Error::None;
    receiver.setErrorCallback([&](isotp::Direction, isotp::Error value, const std::string&) { error = value; });
    receiver.onFrame(isotp::makeFirstFrame(0, uds::Bytes(20, 0x44)));
    receiver.onFrame(isotp::makeConsecutiveFrame(0, 2, uds::Bytes(7, 0x44).data(), 7));
    EXPECT_EQ(error, isotp::Error::SequenceError);
    EXPECT_FALSE(receiver.rxBusy());
}

TEST(IsoTpTransport, RejectsReservedStminFromReceiver) {
    diagnet::EventLoop loop;
    std::vector<isotp::CanFrame> frames;
    isotp::Transport sender(loop, {}, [&](const isotp::CanFrame& frame) { frames.push_back(frame); });
    isotp::Error result = isotp::Error::None;
    sender.setTxCompleteCallback([&](isotp::Error error) { result = error; });
    ASSERT_TRUE(sender.send(uds::Bytes(20, 0x11)));
    sender.onFrame(isotp::makeFlowControl(0, isotp::FlowStatus::ContinueToSend, 0, 0x80));
    EXPECT_EQ(result, isotp::Error::ProtocolError);
    EXPECT_EQ(frames.size(), 1U);
}

TEST(IsoTpTransport, ReportsReceiveTimeoutAndOverflow) {
    diagnet::EventLoop loop;
    std::vector<isotp::CanFrame> frames;
    isotp::Config config;
    config.maxPayload = 16;
    config.consecutiveFrameTimeout = std::chrono::milliseconds(20);
    isotp::Transport receiver(loop, config, [&](const isotp::CanFrame& frame) { frames.push_back(frame); });
    std::vector<isotp::Error> errors;
    receiver.setErrorCallback([&](isotp::Direction, isotp::Error error, const std::string&) { errors.push_back(error); });
    receiver.onFrame(isotp::makeFirstFrame(0, uds::Bytes(20, 0x44)));
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_EQ(frames[0].data[0], 0x32); // FC overflow
    receiver.onFrame(isotp::makeFirstFrame(0, uds::Bytes(12, 0x44)));
    loop.runAfter(std::chrono::milliseconds(50), [&] { loop.quit(); });
    loop.loop();
    ASSERT_EQ(errors.size(), 2U);
    EXPECT_EQ(errors[0], isotp::Error::PayloadTooLarge);
    EXPECT_EQ(errors[1], isotp::Error::ConsecutiveFrameTimeout);
}

} // namespace
