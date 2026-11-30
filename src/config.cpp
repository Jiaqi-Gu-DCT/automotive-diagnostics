#include "diagnet/config.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>

namespace diagnet {

bool Config::load(const std::string& path) {
    std::ifstream input(path);
    if (!input) {
        lastError_ = "cannot open " + path;
        return false;
    }

    values_.clear();
    lastError_.clear();
    std::string section;
    std::string line;
    int lineNumber = 0;
    while (std::getline(input, line)) {
        ++lineNumber;
        line = trim(line);
        if (line.empty() || line.front() == '#' || line.front() == ';') {
            continue;
        }
        if (line.front() == '[' && line.back() == ']') {
            section = trim(line.substr(1, line.size() - 2));
            continue;
        }
        const auto equals = line.find('=');
        if (equals == std::string::npos) {
            std::ostringstream error;
            error << path << ':' << lineNumber << ": expected key=value";
            lastError_ = error.str();
            return false;
        }
        const std::string key = trim(line.substr(0, equals));
        const std::string value = trim(line.substr(equals + 1));
        if (key.empty()) {
            lastError_ = path + ": empty key";
            return false;
        }
        values_[makeKey(section, key)] = value;
    }
    return true;
}

std::string Config::getString(const std::string& section, const std::string& key,
                              const std::string& defaultValue) const {
    const auto it = values_.find(makeKey(section, key));
    return it == values_.end() ? defaultValue : it->second;
}

int Config::getInt(const std::string& section, const std::string& key, int defaultValue) const {
    const auto it = values_.find(makeKey(section, key));
    if (it == values_.end()) {
        return defaultValue;
    }
    try {
        std::size_t consumed = 0;
        const int value = std::stoi(it->second, &consumed);
        return consumed == it->second.size() ? value : defaultValue;
    } catch (...) {
        return defaultValue;
    }
}

bool Config::getBool(const std::string& section, const std::string& key, bool defaultValue) const {
    const auto it = values_.find(makeKey(section, key));
    if (it == values_.end()) {
        return defaultValue;
    }
    std::string value = it->second;
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (value == "true" || value == "1" || value == "yes" || value == "on") {
        return true;
    }
    if (value == "false" || value == "0" || value == "no" || value == "off") {
        return false;
    }
    return defaultValue;
}

std::string Config::trim(const std::string& value) {
    const auto first = std::find_if_not(value.begin(), value.end(),
                                        [](unsigned char c) { return std::isspace(c) != 0; });
    const auto last = std::find_if_not(value.rbegin(), value.rend(),
                                       [](unsigned char c) { return std::isspace(c) != 0; }).base();
    if (first >= last) {
        return {};
    }
    return std::string(first, last);
}

std::string Config::makeKey(const std::string& section, const std::string& key) {
    return section + '\x1f' + key;
}

} // namespace diagnet
