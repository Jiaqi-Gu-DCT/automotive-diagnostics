#include "uds/dtc_store.hpp"

#include "uds/storage.hpp"

#include <filesystem>

// DTC（故障码）支持列表与活动状态
// 先备份、保存失败则还原

namespace uds {

// 将DTC限制为24位，加入支持列表
// 支持不代表当前发生
void DtcStore::registerDtc(std::uint32_t code) {
    supported_.insert(code & 0xFFFFFFU);
}

// 设置DTC的活动状态
bool DtcStore::setStatus(std::uint32_t code, Byte status) {
    code &= 0xFFFFFFU; // & 0xFFFFFFU把uint32_t里DTC的高1字节清零
    registerDtc(code);
    const auto previous = active_.find(code); // 根据码查找记录（也是保存旧的记录）
    const bool hadPrevious = previous != active_.end(); // 是否存在这样的记录
    const Byte previousStatus = hadPrevious ? previous->second : 0; // 状态
    if (status == 0) { // 状态为0则删除
        active_.erase(code);
    } else { // 将状态写入
        active_[code] = status;
    }
    if (!save()) { // 保存失败了
        if (hadPrevious) {
            active_[code] = previousStatus; // 还原
        } else {
            active_.erase(code); // 删除
        }
        return false;
    }
    return true; // 保存成功，状态更新成功
}

// 清楚DTC记录
bool DtcStore::clear(std::uint32_t groupCode) {
    const auto previous = active_;
    if ((groupCode & 0xFFFFFFU) == 0xFFFFFFU) {
        active_.clear(); // groupCode == 0xFFFFFF：清空全部active_（DTC记录）
    } else {
        active_.erase(groupCode & 0xFFFFFFU); // 删除指定的DTC记录
    }
    if (!save()) {
        active_ = previous; // 还原
        return false;
    }
    return true;
}

// DTC状态计数
std::size_t DtcStore::countByMask(Byte mask) const {
    std::size_t count = 0;
    for (const auto& item : active_) {
        // 只要状态字节与掩码有任意共同位，就计入结果（因为共同位表明该种关注的状态触发）
        if ((item.second & mask) != 0) {
            ++count;
        }
    }
    return count;
}

// DTC状态记录
// 逻辑与计数相同，但返回值是将匹配的DtcRecord结构体装入vector返回
std::vector<DtcRecord> DtcStore::reportByMask(Byte mask) const {
    std::vector<DtcRecord> result;
    for (const auto& item : active_) {
        if ((item.second & mask) != 0) {
            result.push_back(DtcRecord{item.first, item.second});
        }
    }
    return result;
}

// 所有支持的DtcRecord记录（无过滤）
std::vector<DtcRecord> DtcStore::reportSupported() const {
    std::vector<DtcRecord> result;
    // 预留容量
    result.reserve(supported_.size());
    for (const std::uint32_t code : supported_) {
        const auto active = active_.find(code);
        result.push_back(DtcRecord{code, active == active_.end() ? static_cast<Byte>(0) : active->second});
    }
    return result;
}

// 加载
bool DtcStore::load(const std::string& path) {
    storagePath_ = path;
    lastError_.clear();
    Bytes data;
    std::string error;
    if (!storage::readFile(path, data, error)) {
        if (!std::filesystem::exists(path)) {
            return true;
        }
        lastError_ = error;
        return false;
    }
    if (data.size() < 12 || !storage::verifyCrc(data) ||
        std::string(data.begin(), data.begin() + 4) != "DTC1") {
        lastError_ = "invalid DTC storage header or CRC";
        return false;
    }
    const std::uint32_t count = readU32(data.data() + 4);
    // 每条活动记录：3字节DTC+1字节状态
    if (data.size() != 8 + static_cast<std::size_t>(count) * 4 + 4) {
        lastError_ = "DTC storage length mismatch";
        return false;
    }
    std::map<std::uint32_t, Byte> loaded;
    std::size_t offset = 8;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint32_t code = readU24(data.data() + offset);
        const Byte status = data[offset + 3];
        offset += 4;
        if (status != 0) {
            loaded[code] = status;
            registerDtc(code);
        }
    }
    active_ = std::move(loaded);
    return true;
}

// 保存
bool DtcStore::save() {
    if (storagePath_.empty()) {
        return true;
    }
    Bytes data{'D', 'T', 'C', '1'};
    appendU32(data, static_cast<std::uint32_t>(active_.size()));
    for (const auto& item : active_) {
        appendU24(data, item.first);
        data.push_back(item.second);
    }
    storage::appendCrc(data);
    std::string error;
    if (!storage::atomicWriteFile(storagePath_, data, error)) {
        lastError_ = error;
        return false;
    }
    return true;
}

} // namespace uds
