#include "diagnet/config.hpp"

#include <gtest/gtest.h>

#include <cstdio>
#include <fstream>
#include <string>
#include <unistd.h>

TEST(Config, LoadsSectionsAndTypedValues) {
    const std::string path = "/tmp/diagnet_config_" + std::to_string(::getpid()) + ".ini";
    {
        std::ofstream output(path);
        output << "# M1 test\n"
               << "[tcp_server]\n"
               << " ip = 127.0.0.1 \n"
               << "port=9000\n"
               << "enabled=yes\n"
               << "bad_number=12x\n";
    }
    diagnet::Config config;
    ASSERT_TRUE(config.load(path)) << config.lastError();
    EXPECT_EQ(config.getString("tcp_server", "ip"), "127.0.0.1");
    EXPECT_EQ(config.getInt("tcp_server", "port", 0), 9000);
    EXPECT_TRUE(config.getBool("tcp_server", "enabled", false));
    EXPECT_EQ(config.getInt("tcp_server", "bad_number", 7), 7);
    EXPECT_EQ(config.getString("missing", "key", "fallback"), "fallback");
    std::remove(path.c_str());
}

TEST(Config, RejectsMalformedLine) {
    const std::string path = "/tmp/diagnet_bad_config_" + std::to_string(::getpid()) + ".ini";
    {
        std::ofstream output(path);
        output << "[server]\nnot-a-setting\n";
    }
    diagnet::Config config;
    EXPECT_FALSE(config.load(path));
    EXPECT_FALSE(config.lastError().empty());
    std::remove(path.c_str());
}
