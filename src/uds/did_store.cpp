#include "uds/did_store.hpp"

#include "uds/storage.hpp"

#include <cctype>
#include <filesystem>

// DID数据管理与持久化

namespace uds {

// 向ECU注册一个DID
void DidStore::registerDid(std::uint16_t did, Bytes initialValue, bool writableValue,
                           Validator validator) {
    definitions_[did] = Definition{std::move(initialValue), writableValue, std::move(validator)};
}

// 根据DID查找定义
bool DidStore::read(std::uint16_t did, Bytes& value) const {
    const auto it = definitions_.find(did);
    if (it == definitions_.end()) {
        return false;
    }
    value = it->second.value;
    return true;
}

// 查询DID是否存在并且是否允许写入
bool DidStore::writable(std::uint16_t did) const {
    const auto it = definitions_.find(did);
    return it != definitions_.end() && it->second.writable;
}

// 处理一次DID的写入
Nrc DidStore::write(std::uint16_t did, const Bytes& value) {
    auto it = definitions_.find(did);
    if (it == definitions_.end() || !it->second.writable) {
        return Nrc::RequestOutOfRange; // 0x31
    }
    if (it->second.validator && !it->second.validator(value)) {
        // 调用检验器，但检验不通过
        return Nrc::RequestOutOfRange; // 0x31
    }
    const Bytes previous = it->second.value; // 保存旧值
    it->second.value = value;
    if (!save()) {
        it->second.value = previous; // 磁盘保存失败，回退旧值
        return Nrc::GeneralReject; // 0x10
    }
    return Nrc::None; // 保存成功
}

// 启动时加载DID文件
bool DidStore::load(const std::string& path) {
    storagePath_ = path;
    lastError_.clear();
    Bytes data;
    std::string error;

    // 读文件错误
    if (!storage::readFile(path, data, error)) {
        // 首次启动时缺少文件属于正常情况，其他错误上报。
        if (!std::filesystem::exists(path)) {
            return true;
        }
        lastError_ = error;
        return false;
    }

    // 基本文件长度（根据save函数，前四字节标识，count四字节，后面的CRC32四字节）
    // 判断：至少具有基本文件长度；CRC验证正确；文件头为“DID1”
    if (data.size() < 12 || !storage::verifyCrc(data) ||
        std::string(data.begin(), data.begin() + 4) != "DID1") {
        lastError_ = "invalid DID storage header or CRC";
        return false;
    }

    // 解析记录
    const std::uint32_t count = readU32(data.data() + 4); // 越过文件头，获取可写条目数
    std::size_t offset = 8; // 当前解析位置，从8字节之后开始（DID,长度,value）
    const std::size_t payloadEnd = data.size() - 4; // 条目区末尾，越过CRC32
    std::map<std::uint16_t, Bytes> persisted; // 临时解析
    for (std::uint32_t i = 0; i < count; ++i) {
        if (offset + 4 > payloadEnd) { 
            // 文件被截断了（读did和length需要4字节，但剩余空间不够4字节）
            lastError_ = "truncated DID record";
            return false;
        }
        const std::uint16_t did = readU16(data.data() + offset);
        const std::uint16_t length = readU16(data.data() + offset + 2);
        offset += 4;
        if (offset + length > payloadEnd) {
            // 实际剩余空间不够value，这是越界读
            lastError_ = "truncated DID value";
            return false;
        }

        // 写入value
        persisted[did] = Bytes(data.begin() + static_cast<std::ptrdiff_t>(offset),
                               data.begin() + static_cast<std::ptrdiff_t>(offset + length));
        offset += length;
    }
    // 文件格式不对（只可能出现<情况）
    if (offset != payloadEnd) {
        lastError_ = "unexpected trailing DID data";
        return false;
    }

    // 合并到definitions_，要么不写，要么完整写
    for (const auto& item : persisted) {
        auto definition = definitions_.find(item.first);
        // 存在且可写，且值通过校验
        if (definition != definitions_.end() && definition->second.writable &&
            (!definition->second.validator || definition->second.validator(item.second))) {
            definition->second.value = item.second;
        }
    }
    return true;
}

// 将所有可写的DID序列化为二进制文件
bool DidStore::save() {
    if (storagePath_.empty()) { // 无需持久化的场景
        return true;
    }
    Bytes data{'D', 'I', 'D', '1'}; // 前四个字节
    std::uint32_t count = 0; // 可写的DID数量
    for (const auto& item : definitions_) {
        if (item.second.writable) {
            ++count;
        }
    }
    appendU32(data, count); // 写入可写的DID数量
    for (const auto& item : definitions_) {
        if (!item.second.writable) {
            continue;
        }// 开始序列化
        appendU16(data, item.first); // DID
        appendU16(data, static_cast<std::uint16_t>(item.second.value.size())); // 长度
        data.insert(data.end(), item.second.value.begin(), item.second.value.end()); // DID对应的实际内容
    }
    storage::appendCrc(data); // 追加CRC32校验码（4字节）
    std::string error;
    if (!storage::atomicWriteFile(storagePath_, data, error)) { // 原子写入
        lastError_ = error;
        return false;
    }
    return true;
}

// VIN有效性验证（车辆的身份证）
bool validVin(const Bytes& value) {
    if (value.size() != 17) { // 长度为17
        return false;
    }
    for (const Byte byte : value) {
        const bool digit = byte >= '0' && byte <= '9';
        const bool letter = byte >= 'A' && byte <= 'Z' && byte != 'I' && byte != 'O' && byte != 'Q';
        if (!digit && !letter) { // 可以是数字，大写字母（除了I/O/Q）
            return false;
        }
    }
    return true;
}

} // namespace uds
