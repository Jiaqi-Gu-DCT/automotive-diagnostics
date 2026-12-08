#pragma once

#include "uds/types.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

// ECU侧状态机

namespace uds {

// M3模拟刷写配置。maxBlockLength包含0x36 SID和1字节块序号。
struct FlashConfig {
    std::uint32_t baseAddress{0x00010000}; // 模拟flash允许下载的起始地址（不能低于此）
    std::uint32_t capacity{1024 * 1024}; // 模拟容量：1MB
    std::size_t maxBlockLength{256}; // 单个0x36请求的最大UDS长度，故而真正的固件数据最多254字节
    std::string directory{"runtime/flash"}; // Flash相关文件的保存目录
};

// 对外可见的下载阶段
enum class FlashTransferState : Byte {
    Idle = 0, // 没有进行中的下载
    Receiving = 1, // 已经开始下载，但是没有收满
    ReadyToExit = 2, //所有声明的固件细节全部确认收到，可以执行0x37
};

// 通过DID暴露给诊断仪的状态（下载过程），外部状态
struct FlashStatus {
    FlashTransferState state{FlashTransferState::Idle}; // ECU是否有未完成的下载？
    std::uint32_t address{0}; // 当前下载写入哪个位置
    std::uint32_t totalSize{0}; // 声明的固件总长度
    std::uint32_t receivedSize{0}; // ECU已确认的字节数
    Byte nextBlockCounter{0}; // 下一块应该使用的序号
    Byte lastBlockCounter{0}; // 上一块已确认的序号
    std::uint32_t receivedCrc{0}; // 已接收固件前缀的CRC32
};

// 已经生效的固件
struct ActiveFirmware {
    std::uint32_t address{0}; // 固件对应的地址
    std::uint32_t crc{0}; // 原始固件payload的CRC32
    Bytes image; // 原始固件内容，不包含M3FW容器头和尾部CRC
};

// OEM状态DID记录：用于断点协商，不属于ISO 14229统一定义的DID
// 若DID为此值，且当前ECU接入了Flash就动态生成状态，不再从DidStore中查找
constexpr std::uint16_t kFlashStatusDid = 0xF1A0; // 22 F1 90的正响应：62 F1 90 <19字节FlashStatus记录>
Bytes encodeFlashStatus(const FlashStatus& status);
bool decodeFlashStatus(const Bytes& record, FlashStatus& status);

// 模拟Flash与UDS下载状态机
// 已确认数据写入download.image，元数据原子写入download.state；
// CRC通过后，完整镜像才原子替换firmware.bin
class FlashMemory {
public:
    explicit FlashMemory(FlashConfig config = {});

    // 启动时恢复已确认进度。没有状态文件属于正常首次启动。
    bool load();

    Bytes requestDownload(const Bytes& request);
    Bytes transferData(const Bytes& request);
    Bytes requestTransferExit(const Bytes& request);

    FlashStatus status() const;
    bool readActiveFirmware(ActiveFirmware& firmware) const;
    const std::string& lastError() const { return lastError_; }

private:
    // 内部状态：比外部状态更完整
    struct TransferState {
        std::uint32_t address{0};
        std::uint32_t totalSize{0};
        std::uint32_t receivedSize{0};
        Byte nextBlockCounter{0};
        Byte lastBlockCounter{0};
        std::uint32_t lastBlockOffset{0}; // 新增：上一块下载后的偏移地址
        std::uint32_t lastBlockSize{0}; // 上一块的块大小
        std::uint32_t receivedCrc{0};

        bool active() const { return totalSize != 0; } 
        FlashTransferState phase() const {
            if (!active()) return FlashTransferState::Idle;
            return receivedSize == totalSize ? FlashTransferState::ReadyToExit
                                             : FlashTransferState::Receiving;
        }
    };

    bool validAddressRange(std::uint32_t address, std::uint32_t size) const;
    bool writeBlock(std::uint32_t offset, const Byte* data, std::size_t size);
    bool readLastBlock(Bytes& data) const;
    bool persistState(const TransferState& state);
    bool decodeState(const Bytes& data, TransferState& state) const;
    bool abortTransfer();
    Bytes downloadResponse() const;

    // 新固件先在download.image中接收，download.state记录它的确认进度；只有完整校验通过，才把它提交为firmware.bin。
    std::string statePath() const { return config_.directory + "/download.state"; } // 已确认的下载元数据（记录进度，已经确认收到哪里了）
    std::string stagingPath() const { return config_.directory + "/download.image"; } // 新下载：暂存固件数据（存新数据）
    std::string firmwarePath() const { return config_.directory + "/firmware.bin"; } // 已生效的固件容器

    FlashConfig config_;
    TransferState state_;
    std::string lastError_;
};

} // namespace uds
