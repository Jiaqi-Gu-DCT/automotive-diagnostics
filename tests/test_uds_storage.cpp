#include "uds/did_store.hpp"
#include "uds/dtc_store.hpp"
#include "uds/storage.hpp"

#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <unistd.h>

namespace uds {
namespace {

Bytes ascii(const std::string& text) { return Bytes(text.begin(), text.end()); }

class UdsStorageTest : public ::testing::Test {
protected:
    void SetUp() override {
        directory = std::filesystem::temp_directory_path() /
                    ("uds_storage_test_" + std::to_string(::getpid()));
        std::filesystem::remove_all(directory);
        std::filesystem::create_directories(directory);
    }
    void TearDown() override { std::filesystem::remove_all(directory); }
    std::filesystem::path directory;
};

TEST_F(UdsStorageTest, CrcMatchesStandardCheckVector) {
    const Bytes input = ascii("123456789");
    EXPECT_EQ(storage::crc32(input.data(), input.size()), 0xCBF43926U);
}

TEST_F(UdsStorageTest, DidPersistsAcrossReloadAndRejectsCorruption) {
    const std::string path = (directory / "dids.bin").string();
    DidStore original;
    original.registerDid(0xF190, ascii("LSVAU2180N2000001"), true, validVin);
    ASSERT_TRUE(original.load(path));
    const Bytes replacement = ascii("LSVAU2180N2000009");
    EXPECT_EQ(original.write(0xF190, replacement), Nrc::None);

    DidStore loaded;
    loaded.registerDid(0xF190, ascii("LSVAU2180N2000001"), true, validVin);
    ASSERT_TRUE(loaded.load(path));
    Bytes value;
    ASSERT_TRUE(loaded.read(0xF190, value));
    EXPECT_EQ(value, replacement);

    std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
    file.seekp(0);
    file.put('X');
    file.close();
    DidStore corrupted;
    corrupted.registerDid(0xF190, ascii("LSVAU2180N2000001"), true, validVin);
    EXPECT_FALSE(corrupted.load(path));
    ASSERT_TRUE(corrupted.read(0xF190, value));
    EXPECT_EQ(value, ascii("LSVAU2180N2000001"));
}

TEST_F(UdsStorageTest, ClearedDtcsDoNotResurrectAfterRestart) {
    const std::string path = (directory / "dtcs.bin").string();
    DtcStore original;
    original.registerDtc(0x900101);
    ASSERT_TRUE(original.load(path));
    ASSERT_TRUE(original.setStatus(0x900101, 0x09));
    ASSERT_TRUE(original.clear(0xFFFFFF));
    EXPECT_EQ(original.activeCount(), 0U);

    DtcStore loaded;
    loaded.registerDtc(0x900101);
    ASSERT_TRUE(loaded.load(path));
    EXPECT_EQ(loaded.activeCount(), 0U);
    EXPECT_EQ(loaded.reportSupported().size(), 1U);
    EXPECT_EQ(loaded.reportSupported()[0].status, 0);
}

} // namespace
} // namespace uds
