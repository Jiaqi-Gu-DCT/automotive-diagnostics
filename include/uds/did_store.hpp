#pragma once

#include "uds/types.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <string>

namespace uds {

class DidStore {
public:
    using Validator = std::function<bool(const Bytes&)>;

    void registerDid(std::uint16_t did, Bytes initialValue, bool writable, Validator validator = {});
    bool read(std::uint16_t did, Bytes& value) const;
    Nrc write(std::uint16_t did, const Bytes& value);
    bool writable(std::uint16_t did) const;

    bool load(const std::string& path);
    bool save();
    const std::string& lastError() const { return lastError_; }

private:
    struct Definition {
        Bytes value; // 当前值
        bool writable{false}; // 是否可写
        Validator validator; // 数据校验器（可选）
    };

    std::map<std::uint16_t, Definition> definitions_;
    std::string storagePath_;
    std::string lastError_;
};

bool validVin(const Bytes& value);

} // namespace uds
