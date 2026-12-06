#include "doip/protocol.hpp"

#include <gtest/gtest.h>

namespace {

TEST(DoipCodec, EncodesBigEndianGenericHeader) {
    const uds::Bytes encoded = doip::encode(doip::PayloadType::RoutingActivationResponse,
                                            {0x0E, 0x80});
    ASSERT_EQ(encoded.size(), 10U);
    EXPECT_EQ(encoded[0], 0x02);
    EXPECT_EQ(encoded[1], 0xFD);
    EXPECT_EQ(encoded[2], 0x00);
    EXPECT_EQ(encoded[3], 0x06);
    EXPECT_EQ(encoded[4], 0x00);
    EXPECT_EQ(encoded[5], 0x00);
    EXPECT_EQ(encoded[6], 0x00);
    EXPECT_EQ(encoded[7], 0x02);
    EXPECT_EQ(encoded[8], 0x0E);
    EXPECT_EQ(encoded[9], 0x80);
}

TEST(DoipCodec, DecodesFragmentedAndCoalescedMessages) {
    doip::Decoder decoder;
    diagnet::Buffer input;
    const uds::Bytes first = doip::encode(doip::PayloadType::AliveCheckRequest);
    const uds::Bytes second = doip::encodeDiagnostic(0x0E80, 0x0002, {0x22, 0xF1, 0x90});
    input.append(first.data(), 5);
    std::vector<doip::Message> messages;
    EXPECT_EQ(decoder.push(input, messages), doip::DecodeError::None);
    EXPECT_TRUE(messages.empty());
    input.append(first.data() + 5, first.size() - 5);
    input.append(second.data(), second.size());
    EXPECT_EQ(decoder.push(input, messages), doip::DecodeError::None);
    ASSERT_EQ(messages.size(), 2U);
    EXPECT_EQ(messages[0].header.payloadType, doip::PayloadType::AliveCheckRequest);
    EXPECT_EQ(messages[0].header.payloadLength, 0U);
    std::uint16_t source = 0;
    std::uint16_t target = 0;
    uds::Bytes payload;
    ASSERT_TRUE(doip::decodeDiagnostic(messages[1], source, target, payload));
    EXPECT_EQ(source, 0x0E80);
    EXPECT_EQ(target, 0x0002);
    EXPECT_EQ(payload, (uds::Bytes{0x22, 0xF1, 0x90}));
    EXPECT_EQ(input.readableBytes(), 0U);
}

TEST(DoipCodec, RejectsInvalidVersionAndInverse) {
    doip::Decoder decoder;
    diagnet::Buffer input;
    uds::Bytes message = doip::encode(doip::PayloadType::AliveCheckRequest);
    message[1] = 0x00;
    input.append(message.data(), message.size());
    std::vector<doip::Message> messages;
    EXPECT_EQ(decoder.push(input, messages), doip::DecodeError::InvalidVersion);
    EXPECT_EQ(input.readableBytes(), 0U);
}

TEST(DoipCodec, RejectsOversizeBeforeBufferingWholePayload) {
    doip::Decoder decoder(64);
    diagnet::Buffer input;
    const uds::Bytes message = doip::encode(doip::PayloadType::DiagnosticMessage,
                                            uds::Bytes(65, 0xAA));
    input.append(message.data(), doip::kHeaderSize);
    std::vector<doip::Message> messages;
    EXPECT_EQ(decoder.push(input, messages), doip::DecodeError::PayloadTooLarge);
    EXPECT_EQ(decoder.offendingHeader().payloadLength, 65U);
}

TEST(DoipCodec, AckUsesReversedAddresses) {
    const uds::Bytes encoded = doip::makeDiagnosticAck(
        doip::PayloadType::DiagnosticPositiveAck, 0x0002, 0x0E80, 0x00, {0x22});
    doip::Decoder decoder;
    diagnet::Buffer input;
    input.append(encoded.data(), encoded.size());
    std::vector<doip::Message> messages;
    ASSERT_EQ(decoder.push(input, messages), doip::DecodeError::None);
    ASSERT_EQ(messages.size(), 1U);
    ASSERT_EQ(messages[0].payload.size(), 6U);
    EXPECT_EQ(uds::readU16(messages[0].payload.data()), 0x0002);
    EXPECT_EQ(uds::readU16(messages[0].payload.data() + 2), 0x0E80);
    EXPECT_EQ(messages[0].payload[4], 0x00);
    EXPECT_EQ(messages[0].payload[5], 0x22);
}

} // namespace
