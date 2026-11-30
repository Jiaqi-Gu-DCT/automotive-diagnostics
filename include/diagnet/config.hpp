#pragma once

#include <map>
#include <string>

namespace diagnet {

// 简单 INI 配置解析：支持 [section]、key=value，以及 # 或 ; 开头的整行注释。
class Config {
public:
    bool load(const std::string& path);
    const std::string& lastError() const { return lastError_; }

    std::string getString(const std::string& section, const std::string& key,
                          const std::string& defaultValue = {}) const;
    int getInt(const std::string& section, const std::string& key, int defaultValue) const;
    bool getBool(const std::string& section, const std::string& key, bool defaultValue) const;

private:
    static std::string trim(const std::string& value);
    static std::string makeKey(const std::string& section, const std::string& key);

    std::map<std::string, std::string> values_;
    std::string lastError_;
};

} // namespace diagnet
