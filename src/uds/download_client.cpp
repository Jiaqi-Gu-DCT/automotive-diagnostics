#include "uds/download_client.hpp"

#include "uds/storage.hpp"

#include <algorithm>
#include <utility>

// 根据当前状态生成下一条UDS请求，收到响应后验证并推进状态

namespace uds {

// 响应检查
bool DownloadClient::responseError(const Bytes& response, Byte positiveSid, std::string& error) {
    if (isNegativeResponse(response)) { // 是否为负响应：假设7F 36 73
        error = nrcName(responseNrc(response)); // 被转换为：WrongBlockSequenceCounter
        return false; // 此处是检查ECU返回的UDS内容
    }
    if (response.empty() || response[0] != positiveSid) { // 检查正响应SID
        error = "unexpected UDS response";
        return false;
    }
    return true;
}

// 用本地镜像和ECU断点初始化
bool DownloadClient::start(Bytes image, std::uint32_t address, const FlashStatus& serverStatus,
                           std::string& error) {
    if (image.empty()) { // 本地固件为空时，没有必要进行断点协商或请求下载
        error = "firmware image is empty";
        return false;
    }
    if (serverStatus.state != FlashTransferState::Idle) { // ECU存在未完成下载
        if (serverStatus.address != address || serverStatus.totalSize != image.size() ||
            serverStatus.receivedSize > image.size()) { // 核对地址和大小
            error = "ECU has an active download for a different address or image size; use 'flash abort'";
            return false;
        }

        // 检查ECU阶段与偏移是否矛盾
        if ((serverStatus.state == FlashTransferState::ReadyToExit &&
             serverStatus.receivedSize != image.size()) ||
            (serverStatus.state == FlashTransferState::Receiving &&
             serverStatus.receivedSize == image.size())) {
            error = "ECU download state and received offset disagree";
            return false;
        }
        // 检查块序号关系
        if ((serverStatus.receivedSize == 0 && serverStatus.nextBlockCounter != 1) ||
            (serverStatus.receivedSize != 0 &&
             static_cast<Byte>(serverStatus.lastBlockCounter + 1U) != serverStatus.nextBlockCounter)) {
            error = "ECU returned an invalid next block counter";
            return false;
        }
        const std::uint32_t prefixCrc = storage::crc32(image.data(), serverStatus.receivedSize);
        if (prefixCrc != serverStatus.receivedCrc) { // 比较本地前缀和ECU前缀CRC
            error = "local firmware prefix does not match the ECU checkpoint; use 'flash abort'";
            return false;
        }
    }

    // 保存本地镜像并计算完整的CRC
    image_ = std::move(image);
    address_ = address;
    imageCrc_ = storage::crc32(image_.data(), image_.size());
    nextOffset_ = serverStatus.state == FlashTransferState::Idle ? 0 : serverStatus.receivedSize;
    nextBlockCounter_ = serverStatus.state == FlashTransferState::Idle ? 1 : serverStatus.nextBlockCounter;
    maxBlockLength_ = 0;
    complete_ = false;
    error.clear();
    return true;
}

// 生成0x34
// 格式固定为request：34 00 44 <4字节地址> <4字节大小>
Bytes DownloadClient::makeRequestDownload() const {
    Bytes request{static_cast<Byte>(ServiceId::RequestDownload), 0x00, 0x44};
    appendU32(request, address_);
    appendU32(request, static_cast<std::uint32_t>(image_.size()));
    return request;
}

// 接受0x74并协商块长
// 格式response：74 <LFI 1字节> <块长>
bool DownloadClient::acceptRequestDownload(const Bytes& response, std::string& error) {
    if (!responseError(response, 0x74, error)) return false; // 检查公共响应格式
    if (response.size() < 2) { // 检查是否包含LFI（只有74但是没有后续字段是不合法的）
        error = "missing RequestDownload lengthFormatIdentifier";
        return false;
    }
    const std::size_t lengthBytes = response[1] >> 4; // 表示maxNumberOfBlockLength字段占几个字节
    if ((response[1] & 0x0F) != 0 || lengthBytes == 0 || lengthBytes > 4 ||
        response.size() != 2 + lengthBytes) {
        error = "invalid RequestDownload lengthFormatIdentifier";
        return false;
    }
    // 解析maxNumberOfBlockLength
    std::uint32_t maximum = 0; // 最终结果是最大块长：例如74 20 01 00 将会被解析为0x100=256
    for (std::size_t i = 0; i < lengthBytes; ++i) maximum = (maximum << 8) | response[2 + i];
    if (maximum < 3 || maximum > kMaxUdsPayload) {
        error = "ECU returned an invalid maxNumberOfBlockLength";
        return false;
    }
    maxBlockLength_ = maximum;
    return true;
}

// 生成下一块，但不提前推进
// 36 01 <image_[0:254]>
// 36 02 <image_[254:508]>
// 36 03 <image_[508:600]>
Bytes DownloadClient::makeTransferData() {
    if (maxBlockLength_ == 0 || nextOffset_ >= image_.size()) return {}; // 当前不能生成块时返回空
    const std::size_t size = std::min(maxBlockLength_ - 2, image_.size() - nextOffset_); // 计算本块长度
    Bytes request{static_cast<Byte>(ServiceId::TransferData), nextBlockCounter_};
    request.insert(request.end(), image_.begin() + nextOffset_, image_.begin() + nextOffset_ + size);
    return request;
    // 该函数不会修改nextOffset_和nextBlockCounter_
}

// 只有合法的0x76才推进
// 76 <nextBlockCounter_ 1字节>
bool DownloadClient::acceptTransferData(const Bytes& response, std::string& error) {
    if (!responseError(response, 0x76, error)) return false;
    if (response.size() != 2 || response[1] != nextBlockCounter_ || nextOffset_ >= image_.size() ||
        maxBlockLength_ == 0) {
        error = "TransferData response does not match the in-flight block";
        return false;
    }
    // 推进已确认的偏移
    nextOffset_ += std::min(maxBlockLength_ - 2, image_.size() - nextOffset_);
    nextBlockCounter_ = static_cast<Byte>(nextBlockCounter_ + 1U);
    return true;
}

// 生成带CRC的0x37
// 37 <imageCrc_ 4字节>
Bytes DownloadClient::makeTransferExit(bool corruptCrcForTest) const {
    Bytes request{static_cast<Byte>(ServiceId::RequestTransferExit)};
    // 若需故障注入，则只翻转CRC最低位：BBEB79D7变为BBEB79D6
    appendU32(request, imageCrc_ ^ (corruptCrcForTest ? 1U : 0U));
    return request;
}

// 最终完成检查
// 77（1字节）
bool DownloadClient::acceptTransferExit(const Bytes& response, std::string& error) {
    if (!responseError(response, 0x77, error)) return false;
    if (response.size() != 1 || nextOffset_ != image_.size()) {
        error = "transfer exit arrived before all firmware bytes were acknowledged";
        return false;
    }
    complete_ = true;
    return true;
}

} // namespace uds
