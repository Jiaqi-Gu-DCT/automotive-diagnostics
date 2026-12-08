#include "uds/flash.hpp"

#include "uds/storage.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <iterator>
#include <unistd.h>
#include <utility>

// ECU侧的模拟Flash+UDS下载状态机，输入完整UDS请求，输出完整UDS响应

namespace uds {
namespace {

constexpr Byte kStateMagic[4] = {'M', '3', 'S', '1'}; // 用于download.state
constexpr Byte kFirmwareMagic[4] = {'M', '3', 'F', 'W'}; // 用于firmware.bin
constexpr std::size_t kStateBytes = 34;      // 状态文件：30字节状态 + 4字节CRC
constexpr std::size_t kFirmwareHeader = 16; // 固件头长度：magic4 + addres4 + size4 + image CRC4

// 从data开始按大端序读取length个字节，组装成一个uint32_t——用于解析ALFID指定的变长地址/长度字段。
std::uint32_t readVariableU32(const Byte* data, std::size_t length) {
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < length; ++i) value = (value << 8) | data[i];
    return value;
}

bool hasMagic(const Bytes& data, const Byte magic[4]) {
    return data.size() >= 4 && std::equal(magic, magic + 4, data.begin());
}

} // namespace

// 状态如何变为19字节
Bytes encodeFlashStatus(const FlashStatus& status) {
    Bytes record{static_cast<Byte>(status.state)};  // 1字节 下载阶段
    appendU32(record, status.address);
    appendU32(record, status.totalSize);
    appendU32(record, status.receivedSize);
    record.push_back(status.nextBlockCounter);
    record.push_back(status.lastBlockCounter);
    appendU32(record, status.receivedCrc);
    return record;
}

// 诊断仪验证状态记录的基本合法性
bool decodeFlashStatus(const Bytes& record, FlashStatus& status) {
    if (record.size() != 19 || record[0] > static_cast<Byte>(FlashTransferState::ReadyToExit)) {
        return false;
    }
    status.state = static_cast<FlashTransferState>(record[0]);
    status.address = readU32(record.data() + 1);
    status.totalSize = readU32(record.data() + 5);
    status.receivedSize = readU32(record.data() + 9);
    status.nextBlockCounter = record[13];
    status.lastBlockCounter = record[14];
    status.receivedCrc = readU32(record.data() + 15);
    if (status.state == FlashTransferState::Idle) {
        return status.totalSize == 0 && status.receivedSize == 0;
    }
    return status.totalSize != 0 && status.receivedSize <= status.totalSize;
}

FlashMemory::FlashMemory(FlashConfig config) : config_(std::move(config)) {}

// 启动恢复入口
bool FlashMemory::load() {
    lastError_.clear();
    state_ = {};
    if (config_.directory.empty() || config_.capacity == 0 ||
        config_.maxBlockLength < 3 || config_.maxBlockLength > kMaxUdsPayload) {
        // maxBlockLength至少：SID counter和1字节的数据
        lastError_ = "invalid flash configuration";
        return false;
    }

    std::error_code ec;
    if (!std::filesystem::exists(statePath(), ec)) { // 没有状态文件是正常的首次启动
        return !ec;
    }
    Bytes data;
    if (!storage::readFile(statePath(), data, lastError_)) return false; // 存在那就读取
    TransferState restored;
    if (!decodeState(data, restored)) { // 解码状态文件
        if (lastError_.empty()) lastError_ = "invalid or corrupted download state";
        return false;
    }
    if (!restored.active()) return true; // Idle状态无需检查暂存文件
    // 没有进行中的下载，即使目录有残留旧的暂存文件也无需据此恢复进度

    const auto stagingSize = std::filesystem::file_size(stagingPath(), ec);
    if (ec || stagingSize != restored.totalSize) { // 活动下载必须存在尺寸正确的暂存文件
        lastError_ = "staging image is missing or has the wrong size";
        return false;
    }
    state_ = restored; // 恢复所必需的文件和元数据是否可信
    return true;
}

bool FlashMemory::validAddressRange(std::uint32_t address, std::uint32_t size) const {
    if (size == 0 || address < config_.baseAddress) return false;
    const std::uint64_t offset = static_cast<std::uint64_t>(address) - config_.baseAddress;
    return offset < config_.capacity && size <= static_cast<std::uint64_t>(config_.capacity) - offset;
}

// 构造0x34正响应
Bytes FlashMemory::downloadResponse() const {
    // LFI高半字节=2：maxNumberOfBlockLength使用2字节大端编码(块长字段2字节)。
    Bytes response{0x20};
    appendU16(response, static_cast<std::uint16_t>(config_.maxBlockLength));
    return makePositiveResponse(ServiceId::RequestDownload, response); // 正响应： 74 20 <最大长度>
}

// 0x34
Bytes FlashMemory::requestDownload(const Bytes& request) {
    if (request.size() < 5) { 
    // 最短合法形式：SID+DFI（数据格式标识：高4位压缩方法，低4位加密方法）+
    // ALFID（地址（低4位表占几字节）和长度（高4位表占几字节）格式标识）+1字节地址+1字节长度
        return makeNegativeResponse(ServiceId::RequestDownload,
                                    Nrc::IncorrectMessageLengthOrInvalidFormat);
    }
    if (request[1] != 0x00) { // 当前profile仅支持未压缩、未加密镜像。
        return makeNegativeResponse(ServiceId::RequestDownload, Nrc::RequestOutOfRange);
    }
    const std::size_t sizeLength = request[2] >> 4;
    const std::size_t addressLength = request[2] & 0x0F;
    if (addressLength == 0 || addressLength > 4 || sizeLength == 0 || sizeLength > 4 ||
        request.size() != 3 + addressLength + sizeLength) {
        return makeNegativeResponse(ServiceId::RequestDownload,
                                    Nrc::IncorrectMessageLengthOrInvalidFormat);
    }
    const std::uint32_t address = readVariableU32(request.data() + 3, addressLength);
    const std::uint32_t size = readVariableU32(request.data() + 3 + addressLength, sizeLength);
    if (!validAddressRange(address, size)) {
        return makeNegativeResponse(ServiceId::RequestDownload, Nrc::RequestOutOfRange);
    }

    // 相同地址和大小表示断点续传，不能清空已确认进度。
    // 若已存在下载：
    if (state_.active()) {
        if (state_.address == address && state_.totalSize == size) return downloadResponse(); // 断点续传
        return makeNegativeResponse(ServiceId::RequestDownload, Nrc::ConditionsNotCorrect);
    }

    // 新下载：
    std::error_code ec;
    std::filesystem::create_directories(config_.directory, ec);
    if (ec) {
        lastError_ = ec.message();
        return makeNegativeResponse(ServiceId::RequestDownload, Nrc::GeneralProgrammingFailure);
    }
    // 新下载将创建目录，并打开download.image
    const int fd = ::open(stagingPath().c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0644);
    if (fd < 0) {
        lastError_ = std::strerror(errno);
        return makeNegativeResponse(ServiceId::RequestDownload, Nrc::GeneralProgrammingFailure);
    }
    bool ok = ::ftruncate(fd, static_cast<off_t>(size)) == 0 && ::fsync(fd) == 0; // 暂存文件预分配为固件总大小并持久化保证
    if (!ok) lastError_ = std::strerror(errno);
    if (::close(fd) != 0 && ok) {
        lastError_ = std::strerror(errno);
        ok = false;
    }
    if (!ok) {
        return makeNegativeResponse(ServiceId::RequestDownload, Nrc::GeneralProgrammingFailure);
    }

    TransferState next;
    next.address = address;
    next.totalSize = size;
    next.nextBlockCounter = 1; // 期望的下一个块序号
    if (!persistState(next)) {
        return makeNegativeResponse(ServiceId::RequestDownload, Nrc::GeneralProgrammingFailure);
    }
    state_ = next;
    return downloadResponse(); // 正响应
}

// 真正的写入一块固件，offset是暂存文件内偏移，非ECU绝对地址
bool FlashMemory::writeBlock(std::uint32_t offset, const Byte* data, std::size_t size) {
    // 打开暂存文件
    const int fd = ::open(stagingPath().c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        lastError_ = std::strerror(errno);
        return false;
    }
    std::size_t written = 0;
    while (written < size) { // 循环写入暂存文件
        const ssize_t count = ::pwrite(fd, data + written, size - written,
                                       static_cast<off_t>(offset + written)); // 直接将内容写道offset即第四个参数处
        if (count > 0) written += static_cast<std::size_t>(count);
        else if (count < 0 && errno == EINTR) continue; // 再次判断条件
        else {
            lastError_ = std::strerror(errno);
            ::close(fd);
            return false;
        }
    }
    // 必须先让数据落盘，再推进download.state中的已确认偏移。
    if (::fsync(fd) != 0) {
        lastError_ = std::strerror(errno);
        ::close(fd);
        return false;
    }
    if (::close(fd) != 0) {
        lastError_ = std::strerror(errno);
        return false;
    }
    return true;
}

// 读取上一块用于重复判断：断点续传/重复块幂等处理
bool FlashMemory::readLastBlock(Bytes& data) const {
    data.assign(state_.lastBlockSize, 0);
    const int fd = ::open(stagingPath().c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    std::size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t count = ::pread(fd, data.data() + offset, data.size() - offset,
                                      static_cast<off_t>(state_.lastBlockOffset + offset));
        if (count > 0) offset += static_cast<std::size_t>(count);
        else if (count < 0 && errno == EINTR) continue;
        else {
            ::close(fd);
            return false;
        }
    }
    return ::close(fd) == 0;
}

// 0x36
Bytes FlashMemory::transferData(const Bytes& request) {
// 请求格式：36 <blockCounter> <data...>；正响应为：76 <blockCounter>
    if (!state_.active()) { // 是否已经下载
        return makeNegativeResponse(ServiceId::TransferData, Nrc::RequestSequenceError);
    }
    if (request.size() < 3 || request.size() > config_.maxBlockLength) {
        // 至少要有SID counter 1字节数据，至多不能超过最大块长（256）
        return makeNegativeResponse(ServiceId::TransferData,
                                    Nrc::IncorrectMessageLengthOrInvalidFormat);
    }
    const Byte counter = request[1]; // 序号
    const Byte* data = request.data() + 2; // 固件数据
    const std::size_t dataSize = request.size() - 2; // 固件数据字节数

    // 上一个块响应丢失时，诊断仪可原样重发；只补ACK，不重复推进偏移。
    if (counter != state_.nextBlockCounter) {
        if (state_.receivedSize != 0 && counter == state_.lastBlockCounter) {
            Bytes previous;
            if (readLastBlock(previous) && previous.size() == dataSize &&
                std::equal(previous.begin(), previous.end(), data)) {
                return makePositiveResponse(ServiceId::TransferData, Bytes{counter});
                // 此时只返回76 <旧counter>
            }
        }
        // 内容不同，这不可接受
        return makeNegativeResponse(ServiceId::TransferData, Nrc::WrongBlockSequenceCounter);
    }
    if (dataSize > state_.totalSize - state_.receivedSize) { // 检查是否超过剩余长度
        return makeNegativeResponse(ServiceId::TransferData, Nrc::RequestOutOfRange);
    }
    if (!writeBlock(state_.receivedSize, data, dataSize)) { // 写入暂存文件download.image
        return makeNegativeResponse(ServiceId::TransferData, Nrc::GeneralProgrammingFailure);
    }

    // 生成下一份状态
    TransferState next = state_;
    next.lastBlockOffset = state_.receivedSize; // 上一块在哪个位置
    next.lastBlockSize = static_cast<std::uint32_t>(dataSize);
    next.lastBlockCounter = counter;
    next.nextBlockCounter = static_cast<Byte>(counter + 1U); // 0xFF后自然回绕到0x00
    next.receivedSize += static_cast<std::uint32_t>(dataSize); 
    next.receivedCrc = storage::crc32Update(state_.receivedCrc, data, dataSize); // 已确认前缀的CRC是什么
    if (!persistState(next)) { // 持久化
        // 数据虽已写入，但状态未前进；同一块重试会覆盖相同位置，语义安全。
        return makeNegativeResponse(ServiceId::TransferData, Nrc::GeneralProgrammingFailure);
    }
    state_ = next;
    return makePositiveResponse(ServiceId::TransferData, Bytes{counter}); // 返回正响应
    // 0x76含义：ECU已经把这一块写入暂存文件，并确认推进下载进度
}

// 放弃暂存下载
bool FlashMemory::abortTransfer() {
    const TransferState idle; // 原子保存idle状态
    if (!persistState(idle)) return false;
    state_ = idle; // 更新内存状态
    std::error_code ec;
    std::filesystem::remove(stagingPath(), ec); // 删除暂存文件
    return true;
}

// 0x37，正常提交与主动中止
// 诊断仪生成 37 <4字节大端CRC32>，此处的CRC是对完整原始固件payload计算的值，请求总长度5字节
Bytes FlashMemory::requestTransferExit(const Bytes& request) {
    // 项目自定义中止记录37 FF；只丢弃暂存区，不影响已生效固件。
    if (request.size() == 2 && request[1] == 0xFF) {
        if (!state_.active()) {
            return makeNegativeResponse(ServiceId::RequestTransferExit, Nrc::RequestSequenceError);
        }
        return abortTransfer()
                   ? makePositiveResponse(ServiceId::RequestTransferExit)
                   : makeNegativeResponse(ServiceId::RequestTransferExit,
                                          Nrc::GeneralProgrammingFailure);
    }
    // 项目自定义完整性记录：37 + 4字节大端CRC32。
    if (request.size() != 5) {
        return makeNegativeResponse(ServiceId::RequestTransferExit,
                                    Nrc::IncorrectMessageLengthOrInvalidFormat);
    }
    if (!state_.active() || state_.receivedSize != state_.totalSize) { // 检查是否收满
        return makeNegativeResponse(ServiceId::RequestTransferExit, Nrc::RequestSequenceError);
    }

    Bytes image;
    if (!storage::readFile(stagingPath(), image, lastError_) || image.size() != state_.totalSize) {
        // 读取完整暂存镜像
        return makeNegativeResponse(ServiceId::RequestTransferExit, Nrc::GeneralProgrammingFailure);
    }
    const std::uint32_t actualCrc = storage::crc32(image.data(), image.size()); // 实际的CRC（重新计算）
    const std::uint32_t expectedCrc = readU32(request.data() + 1);  // 诊断仪提供的CRC
    if (actualCrc != state_.receivedCrc || actualCrc != expectedCrc) { // CRC不一致
        // state_.receivedCrc 每个0x36块写入时累计得到
        abortTransfer(); // 删除暂存文件，旧firmware.bin未被触碰，半成品不能生效。
        return makeNegativeResponse(ServiceId::RequestTransferExit, Nrc::GeneralProgrammingFailure);
    }

    // CRC正确后构造固件容器
    // “M3FW”+下载地址+固件大小+payload CRC32+原始固件内容+容器CRC32
    Bytes container(std::begin(kFirmwareMagic), std::end(kFirmwareMagic));
    appendU32(container, state_.address);
    appendU32(container, state_.totalSize);
    appendU32(container, actualCrc);
    container.insert(container.end(), image.begin(), image.end());
    storage::appendCrc(container);
    // 只有原子替换成功后，新固件才生效
    if (!storage::atomicWriteFile(firmwarePath(), container, lastError_)) {
        // 保留完整暂存区，诊断仪可重试0x37，无需重传整个镜像。
        return makeNegativeResponse(ServiceId::RequestTransferExit, Nrc::GeneralProgrammingFailure);
    }

    // 清理下载状态
    const TransferState idle;
    if (persistState(idle)) {
        state_ = idle;
        std::error_code ec;
        std::filesystem::remove(stagingPath(), ec); // 清理暂存文档
    }
    // 即使idle元数据保存失败，新固件也已完整原子提交；重启后重试0x37是幂等的。
    return makePositiveResponse(ServiceId::RequestTransferExit);
}

// 状态文件的完整格式
bool FlashMemory::persistState(const TransferState& state) {
    Bytes data(std::begin(kStateMagic), std::end(kStateMagic)); // “M3S1”
    appendU32(data, state.address);
    appendU32(data, state.totalSize);
    appendU32(data, state.receivedSize);
    data.push_back(state.nextBlockCounter);
    data.push_back(state.lastBlockCounter);
    appendU32(data, state.lastBlockOffset);
    appendU32(data, state.lastBlockSize);
    appendU32(data, state.receivedCrc); // 前缀CRC
    storage::appendCrc(data); // 整个状态记录CRC
    return storage::atomicWriteFile(statePath(), data, lastError_); // 原子写入：34字节
}

// 状态文件：恢复时验证内部的不变量
bool FlashMemory::decodeState(const Bytes& data, TransferState& state) const {
    if (data.size() != kStateBytes || !hasMagic(data, kStateMagic) || !storage::verifyCrc(data)) {
        return false;
    }

    // 按照偏移解析所有字段
    TransferState decoded;
    decoded.address = readU32(data.data() + 4);
    decoded.totalSize = readU32(data.data() + 8);
    decoded.receivedSize = readU32(data.data() + 12);
    decoded.nextBlockCounter = data[16];
    decoded.lastBlockCounter = data[17];
    decoded.lastBlockOffset = readU32(data.data() + 18);
    decoded.lastBlockSize = readU32(data.data() + 22);
    decoded.receivedCrc = readU32(data.data() + 26);
    if (!decoded.active()) { // 没有活动下载
        if (decoded.receivedSize != 0 || decoded.receivedCrc != 0) return false;
        state = decoded;
        return true;
    }
    if (!validAddressRange(decoded.address, decoded.totalSize) ||
        decoded.receivedSize > decoded.totalSize) return false; // 活动下载基本范围
    if (decoded.receivedSize == 0) {
        if (decoded.nextBlockCounter != 1 || decoded.lastBlockSize != 0 ||
            decoded.receivedCrc != 0) return false; // 尚未收到任何块但部分字段矛盾
    } else {
        // 上一块长度合法且必须正好结束于当前确认偏移
        if (decoded.lastBlockSize == 0 || decoded.lastBlockSize > config_.maxBlockLength - 2 ||
            decoded.lastBlockOffset + decoded.lastBlockSize != decoded.receivedSize ||
            static_cast<Byte>(decoded.lastBlockCounter + 1U) != decoded.nextBlockCounter) {
            return false;
        }
    }
    // 上述检查为了防止一个CRC合法但字段关系不合理的状态文件把下载恢复到错误位置
    state = decoded;
    return true;
}

// 内部状态转成DID状态
FlashStatus FlashMemory::status() const {
    FlashStatus result;
    result.state = state_.phase();
    result.address = state_.address;
    result.totalSize = state_.totalSize;
    result.receivedSize = state_.receivedSize;
    result.nextBlockCounter = state_.nextBlockCounter;
    result.lastBlockCounter = state_.lastBlockCounter;
    result.receivedCrc = state_.receivedCrc;
    return result;
}

// 验证已生效固件
bool FlashMemory::readActiveFirmware(ActiveFirmware& firmware) const {
    Bytes data;
    std::string error;
    // 读取并检查容器：最小长度是16字节头+4字节尾CRC
    if (!storage::readFile(firmwarePath(), data, error) ||
        data.size() < kFirmwareHeader + 4 || !hasMagic(data, kFirmwareMagic) ||
        !storage::verifyCrc(data)) return false;
    const std::uint32_t imageSize = readU32(data.data() + 8);
    // 16字节固件头+payload+4字节尾CRC
    if (static_cast<std::uint64_t>(imageSize) + kFirmwareHeader + 4 != data.size()) return false;
    const std::uint32_t imageCrc = readU32(data.data() + 12); // payload CRC
    const Byte* image = data.data() + kFirmwareHeader;
    if (storage::crc32(image, imageSize) != imageCrc) return false; // payload的CRC不符合

    firmware.address = readU32(data.data() + 4);
    firmware.crc = imageCrc;
    firmware.image.assign(data.begin() + kFirmwareHeader, data.end() - 4);
    return true;
}

} // namespace uds
