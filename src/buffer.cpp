#include "diagnet/buffer.hpp"

#include <algorithm>
#include <cassert>
#include <cstring>

namespace diagnet {

void Buffer::append(const void* data, std::size_t length) {
    if (length == 0) {
        return;
    }
    assert(data != nullptr);
    ensureWritableBytes(length);
    std::memcpy(buffer_.data() + writerIndex_, data, length);
    writerIndex_ += length;
}

void Buffer::ensureWritableBytes(std::size_t length) {
    if (writableBytes() < length) {
        makeSpace(length);
    }
}

void Buffer::retrieve(std::size_t length) {
    if (length < readableBytes()) {
        readerIndex_ += length;
    } else {
        retrieveAll();
    }
}

void Buffer::retrieveAll() { // 清空Buffer中的全部可读数据
    readerIndex_ = 0;
    writerIndex_ = 0;
}

std::string Buffer::retrieveAsString(std::size_t length) {
    length = std::min(length, readableBytes());
    std::string result(peek(), length);
    retrieve(length);
    return result;
}

std::string Buffer::retrieveAllAsString() {
    return retrieveAsString(readableBytes());
}

void Buffer::makeSpace(std::size_t length) {
    const std::size_t readable = readableBytes();
    // 优先搬移并复用已消费空间，空间仍不足时才扩容。
    if (writableBytes() + readerIndex_ >= length) {
        std::memmove(buffer_.data(), peek(), readable);
        readerIndex_ = 0;
        writerIndex_ = readable;
    } else {
        buffer_.resize(writerIndex_ + length);
    }
}

} // namespace diagnet
