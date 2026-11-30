#include "diagnet/buffer.hpp"

#include <gtest/gtest.h>

#include <string>

using diagnet::Buffer;

TEST(Buffer, AppendAndPartialRetrieve) {
    Buffer buffer;
    const std::string first(4096, 'a');
    buffer.append(first);
    ASSERT_EQ(buffer.readableBytes(), first.size());

    buffer.retrieve(4000);
    const std::string second(2048, 'b');
    buffer.append(second); // 追加前会压缩并复用已消费空间，保留未消费的 96 字节。

    std::string expected(96, 'a');
    expected += second;
    EXPECT_EQ(buffer.retrieveAllAsString(), expected);
    EXPECT_EQ(buffer.readableBytes(), 0U);
}

TEST(Buffer, PreservesIncompleteProtocolData) {
    Buffer buffer;
    const std::string bytes("ab\0cd", 5);
    buffer.append(bytes.data(), bytes.size());
    EXPECT_EQ(buffer.retrieveAsString(2), "ab");
    EXPECT_EQ(buffer.readableBytes(), 3U);
    buffer.append("ef", 2);
    // 原始序列为 a、b、NUL、c、d；消费 a、b 后剩余 NUL、c、d，再追加 e、f。
    // 因此逐字节检查，避免把 NUL 当作 C 字符串结尾而误判。
    const std::string remaining = buffer.retrieveAllAsString();
    ASSERT_EQ(remaining.size(), 5U);
    EXPECT_EQ(remaining[0], '\0');
    EXPECT_EQ(remaining.substr(1), "cdef");
}
