#pragma once

#include "uds/flash.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

// 诊断仪侧状态机

namespace uds {

// 传输无关的UDS下载客户端状态机，网络I/O由m2/m4诊断仪负责。
class DownloadClient {
public:
    bool start(Bytes image, std::uint32_t address, const FlashStatus& serverStatus,
               std::string& error);

    Bytes makeRequestDownload() const;
    bool acceptRequestDownload(const Bytes& response, std::string& error);

    Bytes makeTransferData();
    bool acceptTransferData(const Bytes& response, std::string& error);

    Bytes makeTransferExit(bool corruptCrcForTest = false) const;
    bool acceptTransferExit(const Bytes& response, std::string& error);

    std::size_t nextOffset() const { return nextOffset_; }
    std::size_t imageSize() const { return image_.size(); }
    std::size_t maxBlockLength() const { return maxBlockLength_; }
    Byte nextBlockCounter() const { return nextBlockCounter_; }
    std::uint32_t imageCrc() const { return imageCrc_; }
    bool complete() const { return complete_; }

private:
    static bool responseError(const Bytes& response, Byte positiveSid, std::string& error);

    Bytes image_; // 诊断仪准备下载的完整原始固件
    std::uint32_t address_{0}; // 本次请求下载的目标地址
    std::uint32_t imageCrc_{0}; // 完整本地固件的CRC32
    std::size_t nextOffset_{0}; // 下一块固件数据在image_中的起始位置，表示诊断仪已收到0x76确认的进度
    std::size_t maxBlockLength_{0}; // ECU在0x74中返回的最大0x36请求长度
    Byte nextBlockCounter_{1}; // 下一块应使用的序号
    bool complete_{false}; // 只有收到合法的最终0x77，并且所有固件字节都已确认时才变为true
};

} // namespace uds

// 此类没有定义状态枚举，可以通过成员来判断
// maxBlockLength_ == 0 说明尚未接受0x74
// nextOffset < image_.size() 说明还有固件块需要发送
// nextOffset == image_.size() && !complete_ 数据已全部确认，等待0x37完成
// complete_ == true 下载完成