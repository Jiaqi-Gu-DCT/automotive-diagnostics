#pragma once

#include "uds/types.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace isotp {

constexpr std::size_t kClassicCanDataSize = 8; // 经典CAN数据区最多为8字节
constexpr std::size_t kMaxPayloadSize = 4095; // 最长payload字节数

// CAN帧
struct CanFrame {
    std::uint32_t id{0}; // CAN ID（4字节）
    std::uint8_t dlc{0}; // CAN数据区的有效长度（1字节）
    std::array<uds::Byte, kClassicCanDataSize> data{}; // 保存最多八字节数据
};

// CAN数据区第一字节的高4位：PCI 协议控制信息
enum class PciType : uds::Byte {
    // 表示帧类型
    SingleFrame = 0x0, // 单帧 SF，低4位表示UDS长度
    FirstFrame = 0x1, // 首帧 FF，低4位表示总长度的高4位
    ConsecutiveFrame = 0x2, // 连续帧 CF，低4位表示帧序号
    FlowControl = 0x3, // 流控帧 FC，低4位FlowStatus表示流控状态
};

// 流控帧低4位：流控状态
enum class FlowStatus : uds::Byte {
    ContinueToSend = 0x0, // CTS，允许继续发送
    Wait = 0x1, // 接收方暂时没准备好，发送方继续等待
    Overflow = 0x2, // 接收方无法接收，常因为长度或缓冲区超限
};

// 一张CAN帧的解析结果
struct DecodedFrame {
    // SF/FF使用2(完整UDS payload的长度)、7(UDS数据从哪个位置开始)、8（实际携带的UDS数据大小）
    // CF使用3(连续帧序号)、7、8
    // FC使用4、5(一个块可以装多少CAN帧：BS)、6（最小间隔时间 STmin）
    PciType type{PciType::SingleFrame}; // 帧类型（所有帧均使用）
    std::size_t payloadLength{0}; 
    uds::Byte sequenceNumber{0};
    FlowStatus flowStatus{FlowStatus::ContinueToSend};
    uds::Byte blockSize{0};
    uds::Byte stmin{0};
    std::size_t dataOffset{0};
    std::size_t dataSize{0};
};

CanFrame makeSingleFrame(std::uint32_t canId, const uds::Bytes& payload);
CanFrame makeFirstFrame(std::uint32_t canId, const uds::Bytes& payload);
CanFrame makeConsecutiveFrame(std::uint32_t canId, uds::Byte sequenceNumber,
                              const uds::Byte* data, std::size_t size);
CanFrame makeFlowControl(std::uint32_t canId, FlowStatus status,
                         uds::Byte blockSize, uds::Byte stmin);
std::optional<DecodedFrame> decode(const CanFrame& frame);

// Returns false for reserved STmin values. Microsecond values are rounded up
// to milliseconds because M1 timers have millisecond resolution; rounding up
// preserves the required *minimum* separation time.
bool stminToDelay(uds::Byte stmin, std::chrono::milliseconds& delay);

} // namespace isotp
