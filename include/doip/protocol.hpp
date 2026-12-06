#pragma once

#include "diagnet/buffer.hpp"
#include "uds/types.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace doip {

// ISO 13400-2:2019 uses protocol version 0x03.  This project deliberately
// implements the widely deployed 2012 wire format (0x02) and documents it.
constexpr uds::Byte kProtocolVersion = 0x02; // 协议版本
constexpr std::size_t kHeaderSize = 8; // 通用头固定为8字节
constexpr std::size_t kMaxPayloadSize = 4 * 1024 * 1024; // 单个DoIP payload上限 4MB

// 该条DoIP报文属于哪一类别
enum class PayloadType : std::uint16_t { 
    GenericNack = 0x0000, // DoIP通用头负确认
    RoutingActivationRequest = 0x0005, // 诊断仪请求激活诊断路由
    RoutingActivationResponse = 0x0006, // 网关返回路由激活结果
    AliveCheckRequest = 0x0007, // 网关检查设备是否仍在线
    AliveCheckResponse = 0x0008, // 诊断仪回应Alive check
    DiagnosticMessage = 0x8001, // 携带源地址、目标地址和UDS数据
    DiagnosticPositiveAck = 0x8002, // 网关接受诊断报文
    DiagnosticNegativeAck = 0x8003, // 网关拒绝诊断报文
};

// 用于DoIP通用头负确认（0x0000）
enum class GenericNackCode : uds::Byte {
    IncorrectPatternFormat = 0x00,
    UnknownPayloadType = 0x01,
    MessageTooLarge = 0x02,
    OutOfMemory = 0x03,
    InvalidPayloadLength = 0x04,
};

// 用于表示诊断报文没有成功被接受或转发（0x8003）
enum class DiagnosticNackCode : uds::Byte {
    InvalidSourceAddress = 0x02,
    UnknownTargetAddress = 0x03,
    DiagnosticMessageTooLarge = 0x04,
    OutOfMemory = 0x05,
    TargetUnreachable = 0x06,
    UnknownNetwork = 0x07,
    TransportProtocolError = 0x08,
};

// 回顾：Generic NACK由DoIP节点产生； Diagnostic NACK由网关产生
// 而UDS Negative Response由ECU产生，表示UDS服务已抵达ECU但被拒绝执行

// 通用头解析后的表示
struct Header {
    uds::Byte version{kProtocolVersion}; // 协议版本
    PayloadType payloadType{PayloadType::GenericNack}; // 报文类型
    std::uint32_t payloadLength{0}; // payload长度（不包含8字节的通用头）
};

// 一条完整DoIP报文
struct Message {
    Header header; // 通用头解析结果
    uds::Bytes payload; // 完整payload
};

enum class DecodeError {
    None,
    InvalidVersion,
    PayloadTooLarge,
};

class Decoder {
public:
    explicit Decoder(std::size_t maxPayload = kMaxPayloadSize) : maxPayload_(maxPayload) {}

    // Consumes only complete, valid messages. A malformed generic header is a
    // stream-framing error: the TCP connection must be closed after a NACK.
    DecodeError push(diagnet::Buffer& input, std::vector<Message>& messages);
    Header offendingHeader() const { return offendingHeader_; } // 返回最近解析的通用头副本

private:
    std::size_t maxPayload_; // 允许最大的payload
    Header offendingHeader_{}; // 最近检查的通用头
};

uds::Bytes encode(PayloadType type, const uds::Bytes& payload = {});
uds::Bytes encodeDiagnostic(std::uint16_t source, std::uint16_t target,
                            const uds::Bytes& userData);
uds::Bytes makeDiagnosticAck(PayloadType type, std::uint16_t source,
                             std::uint16_t target, uds::Byte code,
                             const uds::Bytes& previousMessage = {});
bool decodeDiagnostic(const Message& message, std::uint16_t& source,
                      std::uint16_t& target, uds::Bytes& userData);
const char* payloadTypeName(PayloadType type);

} // namespace doip
