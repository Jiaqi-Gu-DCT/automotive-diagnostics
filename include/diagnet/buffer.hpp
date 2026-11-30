#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace diagnet {

// 读写位置分离的字节缓冲区。协议模块只消费完整报文，
// 不完整的数据保留在缓冲区中，等待下一次读事件继续拼接。
class Buffer {
public:
    static constexpr std::size_t kInitialSize = 1024;

    Buffer() : buffer_(kInitialSize) {}

    std::size_t readableBytes() const { return writerIndex_ - readerIndex_; }
    std::size_t writableBytes() const { return buffer_.size() - writerIndex_; }
    const char* peek() const { return buffer_.data() + readerIndex_; }
    char* peek() { return buffer_.data() + readerIndex_; }

    void append(const void* data, std::size_t length);
    void append(const std::string& data) { append(data.data(), data.size()); }
    void ensureWritableBytes(std::size_t length);

    void retrieve(std::size_t length);
    void retrieveAll();
    std::string retrieveAsString(std::size_t length);
    std::string retrieveAllAsString();

private:
    void makeSpace(std::size_t length);

    std::vector<char> buffer_;
    std::size_t readerIndex_{0};
    std::size_t writerIndex_{0};
};

} // namespace diagnet
