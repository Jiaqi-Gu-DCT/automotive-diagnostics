#pragma once

#include "uds/types.hpp"

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace uds {

struct DtcRecord {
    std::uint32_t code{0}; // 三字节故障码
    Byte status{0}; // 状态码
};

class DtcStore {
public:
    void registerDtc(std::uint32_t code);
    bool setStatus(std::uint32_t code, Byte status);
    bool clear(std::uint32_t groupCode);

    std::size_t countByMask(Byte mask) const;
    std::vector<DtcRecord> reportByMask(Byte mask) const;
    std::vector<DtcRecord> reportSupported() const;
    std::size_t activeCount() const { return active_.size(); }

    bool load(const std::string& path);
    bool save();
    const std::string& lastError() const { return lastError_; }

private:
    std::set<std::uint32_t> supported_;
    std::map<std::uint32_t, Byte> active_;
    std::string storagePath_;
    std::string lastError_;
};

} // namespace uds
