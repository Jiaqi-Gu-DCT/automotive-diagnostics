#include "isotp/codec.hpp"

#include <algorithm>

// 无状态的单个CAN帧编解码器

namespace isotp {

// 生成SF单帧
CanFrame makeSingleFrame(std::uint32_t canId, const uds::Bytes& payload) {
    if (payload.empty() || payload.size() > 7) {
        return {};
    }
    CanFrame frame;
    frame.id = canId;
    frame.dlc = 8;
    frame.data[0] = static_cast<uds::Byte>(payload.size()); // 这个size肯定小于等于7 最大情况data[0]=07
    // 故前面无需刻意补0提示这是单帧
    std::copy(payload.begin(), payload.end(), frame.data.begin() + 1);
    return frame;
}

// 生成FF首帧（多帧的首帧）
CanFrame makeFirstFrame(std::uint32_t canId, const uds::Bytes& payload) {
    if (payload.size() < 8 || payload.size() > kMaxPayloadSize) {
        return {};
    }
    CanFrame frame;
    frame.id = canId;
    frame.dlc = 8;
    // 构造payload长度的高4位作为data[0]的低4位，帧类型也写入了data[0]的高4位
    frame.data[0] = static_cast<uds::Byte>(0x10U | ((payload.size() >> 8) & 0x0FU));
    // 构造payload长度的低8位作为data[1]
    frame.data[1] = static_cast<uds::Byte>(payload.size() & 0xFFU);
    // 复制6字节的UDS
    std::copy_n(payload.begin(), 6, frame.data.begin() + 2);
    return frame;
}

// 生成连续帧CF，接收：序号 + 一段原始数据指针 + 数据长度
CanFrame makeConsecutiveFrame(std::uint32_t canId, uds::Byte sequenceNumber,
                              const uds::Byte* data, std::size_t size) {
    if (data == nullptr || size == 0 || size > 7) {
        // 最多能携带7字节数据
        return {};
    }
    CanFrame frame;
    frame.id = canId;
    frame.dlc = 8;
    // 写入帧类型2、帧序号（超过15后，开始回绕为0）
    frame.data[0] = static_cast<uds::Byte>(0x20U | (sequenceNumber & 0x0FU));
    // 复制数据
    std::copy_n(data, size, frame.data.begin() + 1);
    return frame;
}

// 生成流控帧FC，接收流控状态、BS、STmin
CanFrame makeFlowControl(std::uint32_t canId, FlowStatus status,
                         uds::Byte blockSize, uds::Byte stmin) {
    CanFrame frame;
    frame.id = canId;
    frame.dlc = 8;
    // 写入帧类型3、状态
    frame.data[0] = static_cast<uds::Byte>(0x30U | (static_cast<uds::Byte>(status) & 0x0FU));
    frame.data[1] = blockSize;
    frame.data[2] = stmin;
    return frame;
}

// 统一解析一张CAN帧
// 为什么采取optional？解析失败的情况根本不是一种解码帧，根本没有有效结果，只能std::nullopt
std::optional<DecodedFrame> decode(const CanFrame& frame) {
    // 检查DLC：至少为1，至少为8，至少要有1字节的PCI才能识别帧的类型
    if (frame.dlc == 0 || frame.dlc > kClassicCanDataSize) {
        return std::nullopt;
    }
    DecodedFrame result;
    // 取第一字节的高4位。即帧类型，开始进入分支
    result.type = static_cast<PciType>((frame.data[0] >> 4) & 0x0FU);
    switch (result.type) {
        case PciType::SingleFrame: {
            // 单帧 SF
            const std::size_t length = frame.data[0] & 0x0FU;
            // 长度不足与超限，DLC中实际数据不足
            if (length == 0 || length > 7 || length + 1 > frame.dlc) {
                return std::nullopt;
            }
            result.payloadLength = length;
            result.dataOffset = 1;
            result.dataSize = length;
            return result;
        }
        case PciType::FirstFrame: {
            // 首帧 FF
            const std::size_t length = ((frame.data[0] & 0x0FU) << 8) | frame.data[1]; // UDS总长度
            if (frame.dlc != 8 || length < 8 || length > kMaxPayloadSize) {
                return std::nullopt;
            }
            result.payloadLength = length;
            result.dataOffset = 2;
            result.dataSize = 6;
            return result;
        }
        case PciType::ConsecutiveFrame:
            // 连续帧 CF
            if (frame.dlc < 2) {
                return std::nullopt;
            }
            result.sequenceNumber = frame.data[0] & 0x0FU;
            result.dataOffset = 1;
            result.dataSize = frame.dlc - 1;
            return result;
        case PciType::FlowControl: {
            // 流控帧 FC
            const uds::Byte status = frame.data[0] & 0x0FU;
            if (frame.dlc < 3 || status > static_cast<uds::Byte>(FlowStatus::Overflow)) {
                return std::nullopt;
            }
            result.flowStatus = static_cast<FlowStatus>(status);
            result.blockSize = frame.data[1];
            result.stmin = frame.data[2];
            return result;
        }
        default:
            // 我不认识你啊
            return std::nullopt;
    }
}

// 将STmin转成M1定时器间隔
bool stminToDelay(uds::Byte stmin, std::chrono::milliseconds& delay) {
    if (stmin <= 0x7F) {
        // 0~127毫秒
        // 直接表示毫秒（0代表不要求额外间隔，连续生成CF）
        delay = std::chrono::milliseconds(stmin);
        return true;
    }
    if (stmin >= 0xF1 && stmin <= 0xF9) {
        // 100~900微秒：低4位表示微秒值得百位倍数
        const std::uint32_t microseconds = (stmin & 0x0FU) * 100U; // 百微秒
        delay = std::chrono::milliseconds((microseconds + 999U) / 1000U); // 整数向上取整转换为毫秒
        // 其实最终都转换为1毫秒了
        return true;
    }
    return false;
}

} // namespace isotp
