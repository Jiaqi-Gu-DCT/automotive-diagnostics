#include "uds/storage.hpp"

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

// 文件完整性与原子保存

namespace uds::storage {

// 计算一段字节的CRC32，用于检查文件是否损坏
// CRC32是一种32位的检错码：把任意长度的数据算成一个32位整数，收发双方各算一次，值不一致就说明数据在传输/存储中出错了
std::uint32_t crc32Update(std::uint32_t previous, const Byte* data, std::size_t length) {
    // 去掉上一轮最终异或，续算后再恢复标准CRC32的外部表示。
    std::uint32_t crc = previous ^ 0xFFFFFFFFU;
    for (std::size_t i = 0; i < length; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1U) ? 0xEDB88320U : 0U);
        }
    }
    return crc ^ 0xFFFFFFFFU;
}

std::uint32_t crc32(const Byte* data, std::size_t length) { // 一次性计算
    return crc32Update(0, data, length);
}

bool readFile(const std::string& path, Bytes& output, std::string& error) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        error = std::strerror(errno);
        return false;
    }
    output.clear();
    Byte buffer[4096];
    while (true) { // 循环读
        const ssize_t count = ::read(fd, buffer, sizeof(buffer));
        if (count > 0) {
            output.insert(output.end(), buffer, buffer + count);
        } else if (count == 0) {
            break; // 读完
        } else if (errno != EINTR) {
            error = std::strerror(errno);
            ::close(fd);
            return false;
        }
    }
    ::close(fd);
    return true;
}

// 持久化关键实现：原子写文件
// 语义：成功返回true，目标文件一定是完整的新内容；
//      失败返回false，目标文件保持原状（或不存在），error说明原因。
bool atomicWriteFile(const std::string& path, const Bytes& data, std::string& error) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path destination(path);

    if (path.empty()) { error = "empty path"; return false; }

    // 1. 父目录：确保目标所在目录存在，若为空则表示就在当前目录，无需创建
    if (!destination.parent_path().empty()) {
        fs::create_directories(destination.parent_path(), ec);
        if (ec) { error = ec.message(); return false; }
    }

    // 2.唯一临时文件：mkstemp原子创建,使得正式文件在写入期间仍保持完整
    // mkstemp要求模板末尾必须是6个X，调用成功时会将其替换为随机字符。
    std::string tmpl = path + ".tmp.XXXXXX";
    int fd = ::mkstemp(tmpl.data());
    if (fd < 0) { error = std::strerror(errno); return false; }
    ::fcntl(fd, F_SETFD, FD_CLOEXEC);

    // 3.写循环：处理部分写和 EINTR
    std::size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t count = ::write(fd, data.data() + offset, data.size() - offset);
        if (count > 0) {
            offset += static_cast<std::size_t>(count);
        } else if (count < 0 && errno == EINTR) {
            continue;
        } else {
            error = std::strerror(errno);
            ::close(fd);
            ::unlink(tmpl.c_str());
            return false;
        }
    }

    // 4. fsync数据+close
    if (::fsync(fd) != 0) {
        error = std::strerror(errno);
        ::close(fd);
        ::unlink(tmpl.c_str());
        return false;
    }
    if (::close(fd) != 0) {
        error = std::strerror(errno);
        ::unlink(tmpl.c_str());
        return false;
    }

    // 5. rename：原子替换目标
    if (::rename(tmpl.c_str(), path.c_str()) != 0) {
        error = std::strerror(errno);
        ::unlink(tmpl.c_str());
        return false;
    }

    // 6. fsync 父目录：保证rename本身落盘
    const fs::path parent = destination.parent_path().empty() ? fs::path(".") : destination.parent_path();
    int dfd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
        ::fsync(dfd);
        ::close(dfd);
    }
    return true;
}

// 对当前文件内容计算CRC32,追加到末尾
void appendCrc(Bytes& data) {
    appendU32(data, crc32(data.data(), data.size()));
}

// 读取文件最后4字节作为期望CRC32，再对前面的内容重新计算，二者一致认为内容完整
bool verifyCrc(const Bytes& data) {
    if (data.size() < 4) {
        return false;
    }
    const std::uint32_t expected = readU32(data.data() + data.size() - 4); // 指向最后4字节
    return expected == crc32(data.data(), data.size() - 4);
}

} 
