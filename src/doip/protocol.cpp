#include "doip/protocol.hpp"

#include <cstring>

// 把字节编码为DoIP报文；从TCP字节流中拆出完整的DoIP报文
// DoIP报文格式：<协议版本 1> <版本反码 1> <payload类型 2> <payload长度 4> <源地址SA 1> <目的地址TA 1> <UDS>

namespace doip {

// 取出TCP字节流中完整的DoIP报文
DecodeError Decoder::push(diagnet::Buffer& input, std::vector<Message>& messages) {
    // 一次TCP回调中可能包含多条完整的DoIP报文
    while (input.readableBytes() >= kHeaderSize) { // 至少要有8字节的通用头
        const auto* bytes = reinterpret_cast<const uds::Byte*>(input.peek()); // 当前读位置
        offendingHeader_.version = bytes[0]; // 版本
        offendingHeader_.payloadType = static_cast<PayloadType>(uds::readU16(bytes + 2)); // 类型
        offendingHeader_.payloadLength = uds::readU32(bytes + 4); // 长度

        // 检查版本和版本反码
        if (bytes[0] != kProtocolVersion || bytes[1] != static_cast<uds::Byte>(~kProtocolVersion)) {
            // 当前字节流不可信，全部清除之
            input.retrieveAll();
            return DecodeError::InvalidVersion;
        }
        // 超出长度上限
        if (offendingHeader_.payloadLength > maxPayload_) {
            input.retrieveAll();
            return DecodeError::PayloadTooLarge;
        }

        // 完整报文长度
        const std::size_t total = kHeaderSize + offendingHeader_.payloadLength;
        // 不完整，半包等待
        if (input.readableBytes() < total) {
            return DecodeError::None;
        }

        Message message;
        message.header = offendingHeader_;
        // 清空当前内容，用新范围替换之
        message.payload.assign(bytes + kHeaderSize, bytes + total);
        messages.push_back(std::move(message));
        input.retrieve(total);
    }
    // Buffer原样保留，等待下一次TCP数据到达
    return DecodeError::None;
}

// 构造通用的DoIP报文（输入类型、payload）
uds::Bytes encode(PayloadType type, const uds::Bytes& payload) {
    // 版本+版本反码  各占1字节
    uds::Bytes result{kProtocolVersion, static_cast<uds::Byte>(~kProtocolVersion)};
    // 类型 2字节
    uds::appendU16(result, static_cast<std::uint16_t>(type));
    // 长度 4字节
    uds::appendU32(result, static_cast<std::uint32_t>(payload.size()));
    // 追加payload
    result.insert(result.end(), payload.begin(), payload.end());
    return result;
}

// 构造诊断请求或响应（源地址、目标地址、payload）
uds::Bytes encodeDiagnostic(std::uint16_t source, std::uint16_t target,
                            const uds::Bytes& userData) {
    // 组装诊断payload
    uds::Bytes payload;
    uds::appendU16(payload, source); 
    uds::appendU16(payload, target);
    payload.insert(payload.end(), userData.begin(), userData.end());

    // 添加DoIP通用头（版本号、版本号反码各1字节；payload类型两字节；payload长度4字节）
    return encode(PayloadType::DiagnosticMessage, payload);
}

// 构造诊断ACK/NACK：code应该是DoIP的ACK/NACK码
uds::Bytes makeDiagnosticAck(PayloadType type, std::uint16_t source,
                             std::uint16_t target, uds::Byte code,
                             const uds::Bytes& previousMessage) {
    uds::Bytes payload;
    uds::appendU16(payload, source);
    uds::appendU16(payload, target);
    payload.push_back(code);
    payload.insert(payload.end(), previousMessage.begin(), previousMessage.end());
    return encode(type, payload);
}

// 拆解出地址和UDS数据：message是输入的完整的DoIP报文，后面三个参数是输出
bool decodeDiagnostic(const Message& message, std::uint16_t& source,
                      std::uint16_t& target, uds::Bytes& userData) {
    if (message.header.payloadType != PayloadType::DiagnosticMessage ||
        message.payload.size() < 5) {
    // 类型必须是8001， payload字节数至少为5（否则说明没有UDS数据）
        return false;
    }
    source = uds::readU16(message.payload.data());
    target = uds::readU16(message.payload.data() + 2);
    userData.assign(message.payload.begin() + 4, message.payload.end());
    return true;
}

// 将枚举转换为日志文字
const char* payloadTypeName(PayloadType type) {
    switch (type) {
        case PayloadType::GenericNack: return "GenericNack";
        case PayloadType::RoutingActivationRequest: return "RoutingActivationRequest";
        case PayloadType::RoutingActivationResponse: return "RoutingActivationResponse";
        case PayloadType::AliveCheckRequest: return "AliveCheckRequest";
        case PayloadType::AliveCheckResponse: return "AliveCheckResponse";
        case PayloadType::DiagnosticMessage: return "DiagnosticMessage";
        case PayloadType::DiagnosticPositiveAck: return "DiagnosticPositiveAck";
        case PayloadType::DiagnosticNegativeAck: return "DiagnosticNegativeAck";
        default: return "Unknown";
    }
}

} // namespace doip
