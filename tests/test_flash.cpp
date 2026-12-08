#include "uds/download_client.hpp"
#include "uds/flash.hpp"
#include "uds/server.hpp"
#include "uds/storage.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <unistd.h>

namespace uds {
namespace {

Bytes downloadRequest(std::uint32_t address, std::uint32_t size) {
    Bytes request{0x34, 0x00, 0x44};
    appendU32(request, address);
    appendU32(request, size);
    return request;
}

Bytes blockRequest(Byte counter, const Bytes& image, std::size_t offset, std::size_t size) {
    Bytes request{0x36, counter};
    request.insert(request.end(), image.begin() + offset, image.begin() + offset + size);
    return request;
}

Bytes exitRequest(std::uint32_t crc) {
    Bytes request{0x37};
    appendU32(request, crc);
    return request;
}

void expectNrc(const Bytes& response, ServiceId service, Nrc nrc) {
    EXPECT_EQ(response, makeNegativeResponse(service, nrc));
}

class FlashTest : public ::testing::Test {
protected:
    void SetUp() override {
        directory = std::filesystem::temp_directory_path() /
                    ("m3_flash_test_" + std::to_string(::getpid()));
        std::filesystem::remove_all(directory);
        config.directory = directory.string();
        config.baseAddress = 0x00010000;
        config.capacity = 1024 * 1024;
        config.maxBlockLength = 256;
        flash = std::make_unique<FlashMemory>(config);
        ASSERT_TRUE(flash->load()) << flash->lastError();
    }

    void TearDown() override { std::filesystem::remove_all(directory); }

    void enterProgramming(UdsServer& server) {
        ASSERT_EQ(server.handleRequest({0x10, 0x03})[0], 0x50);
        const Bytes seed = server.handleRequest({0x27, 0x01});
        ASSERT_EQ(seed.size(), 6U);
        Bytes key{0x27, 0x02};
        appendU32(key, SecurityAccess::computeKey(readU32(seed.data() + 2)));
        ASSERT_EQ(server.handleRequest(key), Bytes({0x67, 0x02}));
        ASSERT_EQ(server.handleRequest({0x10, 0x02})[0], 0x50);
        ASSERT_EQ(server.session(), Session::Programming);
    }

    std::unique_ptr<UdsServer> makeServer(FlashMemory& memory) {
        return std::make_unique<UdsServer>(dids, dtcs, ServerConfig{},
                                           [] { return 0x12345678U; }, &memory);
    }

    void downloadAll(FlashMemory& memory, const Bytes& image, std::uint32_t address = 0x00010000) {
        ASSERT_EQ(memory.requestDownload(downloadRequest(address, image.size()))[0], 0x74);
        std::size_t offset = 0;
        Byte counter = 1;
        while (offset < image.size()) {
            const std::size_t size = std::min<std::size_t>(254, image.size() - offset);
            const Bytes response = memory.transferData(blockRequest(counter, image, offset, size));
            ASSERT_EQ(response, Bytes({0x76, counter})) << "offset=" << offset;
            offset += size;
            counter = static_cast<Byte>(counter + 1U);
        }
        ASSERT_EQ(memory.status().state, FlashTransferState::ReadyToExit);
        ASSERT_EQ(memory.requestTransferExit(exitRequest(storage::crc32(image.data(), image.size()))),
                  Bytes({0x77}));
    }

    std::filesystem::path directory;
    FlashConfig config;
    std::unique_ptr<FlashMemory> flash;
    DidStore dids;
    DtcStore dtcs;
};

TEST_F(FlashTest, EnforcesProgrammingSessionAndDownloadFormat) {
    UdsServer withoutFlash(dids, dtcs);
    expectNrc(withoutFlash.handleRequest(downloadRequest(0x10000, 8)),
              ServiceId::RequestDownload, Nrc::ServiceNotSupported);

    auto server = makeServer(*flash);
    expectNrc(server->handleRequest(downloadRequest(0x10000, 8)),
              ServiceId::RequestDownload, Nrc::ServiceNotSupportedInActiveSession);
    enterProgramming(*server);

    expectNrc(server->handleRequest({0x34, 0x00, 0x44, 0x00}),
              ServiceId::RequestDownload, Nrc::IncorrectMessageLengthOrInvalidFormat);
    expectNrc(server->handleRequest({0x34, 0x01, 0x11, 0x00, 0x01}),
              ServiceId::RequestDownload, Nrc::RequestOutOfRange);
    expectNrc(server->handleRequest(downloadRequest(0x10000, 0)),
              ServiceId::RequestDownload, Nrc::RequestOutOfRange);
    expectNrc(server->handleRequest(downloadRequest(0x00000010, 8)),
              ServiceId::RequestDownload, Nrc::RequestOutOfRange);

    const Bytes accepted = server->handleRequest(downloadRequest(0x10000, 8));
    EXPECT_EQ(accepted, Bytes({0x74, 0x20, 0x01, 0x00}));
    expectNrc(server->handleRequest(downloadRequest(0x10000, 9)),
              ServiceId::RequestDownload, Nrc::ConditionsNotCorrect);
    EXPECT_EQ(server->handleRequest({0x37, 0xFF}), Bytes({0x77}));
}

TEST_F(FlashTest, ChecksSequenceDuplicateAndOverrun) {
    const Bytes image{0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
    ASSERT_EQ(flash->requestDownload(downloadRequest(0x10000, image.size()))[0], 0x74);
    expectNrc(flash->transferData(blockRequest(2, image, 0, 4)),
              ServiceId::TransferData, Nrc::WrongBlockSequenceCounter);

    const Bytes first = blockRequest(1, image, 0, 4);
    EXPECT_EQ(flash->transferData(first), Bytes({0x76, 0x01}));
    EXPECT_EQ(flash->transferData(first), Bytes({0x76, 0x01}));
    EXPECT_EQ(flash->status().receivedSize, 4U);
    expectNrc(flash->transferData(blockRequest(1, image, 4, 4)),
              ServiceId::TransferData, Nrc::WrongBlockSequenceCounter);

    Bytes overrun{0x36, 0x02};
    overrun.insert(overrun.end(), 7, 0xAA);
    expectNrc(flash->transferData(overrun), ServiceId::TransferData, Nrc::RequestOutOfRange);
    EXPECT_EQ(flash->transferData(blockRequest(2, image, 4, 6)), Bytes({0x76, 0x02}));
    expectNrc(flash->transferData(blockRequest(3, image, 0, 1)),
              ServiceId::TransferData, Nrc::RequestOutOfRange);
    expectNrc(flash->requestTransferExit({0x37}),
              ServiceId::RequestTransferExit, Nrc::IncorrectMessageLengthOrInvalidFormat);
}

TEST_F(FlashTest, RestartsAndResumesFromPersistentEcuStatus) {
    Bytes image(600);
    for (std::size_t i = 0; i < image.size(); ++i) image[i] = static_cast<Byte>((i * 17) & 0xFF);
    ASSERT_EQ(flash->requestDownload(downloadRequest(0x10000, image.size()))[0], 0x74);
    const Bytes first = blockRequest(1, image, 0, 254);
    ASSERT_EQ(flash->transferData(first), Bytes({0x76, 0x01}));

    flash = std::make_unique<FlashMemory>(config);
    ASSERT_TRUE(flash->load()) << flash->lastError();
    EXPECT_EQ(flash->status().receivedSize, 254U);
    EXPECT_EQ(flash->status().nextBlockCounter, 2);
    EXPECT_EQ(flash->status().receivedCrc, storage::crc32(image.data(), 254));

    auto server = makeServer(*flash);
    enterProgramming(*server);
    const Bytes statusResponse = server->handleRequest({0x22, 0xF1, 0xA0});
    ASSERT_EQ(statusResponse.size(), 22U);
    FlashStatus status;
    ASSERT_TRUE(decodeFlashStatus(Bytes(statusResponse.begin() + 3, statusResponse.end()), status));
    EXPECT_EQ(status.receivedSize, 254U);

    EXPECT_EQ(server->handleRequest(downloadRequest(0x10000, image.size()))[0], 0x74);
    // 假设上一块正响应曾丢失：ECU原样重确认，但不把receivedSize写成508。
    EXPECT_EQ(server->handleRequest(first), Bytes({0x76, 0x01}));
    EXPECT_EQ(flash->status().receivedSize, 254U);

    std::size_t offset = 254;
    Byte counter = 2;
    while (offset < image.size()) {
        const std::size_t size = std::min<std::size_t>(254, image.size() - offset);
        EXPECT_EQ(server->handleRequest(blockRequest(counter, image, offset, size)),
                  Bytes({0x76, counter}));
        offset += size;
        counter = static_cast<Byte>(counter + 1U);
    }
    EXPECT_EQ(server->handleRequest(exitRequest(storage::crc32(image.data(), image.size()))),
              Bytes({0x77}));

    ActiveFirmware active;
    ASSERT_TRUE(flash->readActiveFirmware(active));
    EXPECT_EQ(active.image, image);
    EXPECT_EQ(active.address, 0x10000U);
    flash = std::make_unique<FlashMemory>(config);
    ASSERT_TRUE(flash->load());
    EXPECT_EQ(flash->status().state, FlashTransferState::Idle);
    ASSERT_TRUE(flash->readActiveFirmware(active));
    EXPECT_EQ(active.image, image);
}

TEST_F(FlashTest, CrcFailurePreservesPreviousFirmwareAndAllowsRetry) {
    const Bytes oldImage{'O', 'L', 'D', '-', 'F', 'W'};
    downloadAll(*flash, oldImage);

    Bytes newImage(300, 0x5A);
    ASSERT_EQ(flash->requestDownload(downloadRequest(0x10000, newImage.size()))[0], 0x74);
    ASSERT_EQ(flash->transferData(blockRequest(1, newImage, 0, 254)), Bytes({0x76, 0x01}));
    ASSERT_EQ(flash->transferData(blockRequest(2, newImage, 254, 46)), Bytes({0x76, 0x02}));
    expectNrc(flash->requestTransferExit(exitRequest(0xDEADBEEF)),
              ServiceId::RequestTransferExit, Nrc::GeneralProgrammingFailure);
    EXPECT_EQ(flash->status().state, FlashTransferState::Idle);

    ActiveFirmware active;
    ASSERT_TRUE(flash->readActiveFirmware(active));
    EXPECT_EQ(active.image, oldImage);

    downloadAll(*flash, newImage);
    ASSERT_TRUE(flash->readActiveFirmware(active));
    EXPECT_EQ(active.image, newImage);
}

TEST_F(FlashTest, WrapsBlockCounterAfter255) {
    Bytes image(254 * 258 + 17);
    for (std::size_t i = 0; i < image.size(); ++i) image[i] = static_cast<Byte>((i * 31 + 7) & 0xFF);
    ASSERT_EQ(flash->requestDownload(downloadRequest(0x10000, image.size()))[0], 0x74);

    std::size_t offset = 0;
    Byte counter = 1;
    bool sawFf = false;
    bool sawZero = false;
    while (offset < image.size()) {
        const std::size_t size = std::min<std::size_t>(254, image.size() - offset);
        ASSERT_EQ(flash->transferData(blockRequest(counter, image, offset, size)),
                  Bytes({0x76, counter}));
        sawFf = sawFf || counter == 0xFF;
        sawZero = sawZero || counter == 0x00;
        offset += size;
        counter = static_cast<Byte>(counter + 1U);
    }
    EXPECT_TRUE(sawFf);
    EXPECT_TRUE(sawZero);
    EXPECT_EQ(flash->requestTransferExit(exitRequest(storage::crc32(image.data(), image.size()))),
              Bytes({0x77}));
    ActiveFirmware active;
    ASSERT_TRUE(flash->readActiveFirmware(active));
    EXPECT_EQ(active.image, image);
}

TEST_F(FlashTest, AbortAndCorruptStateFailClosed) {
    expectNrc(flash->requestTransferExit({0x37, 0xFF}),
              ServiceId::RequestTransferExit, Nrc::RequestSequenceError);
    const Bytes image(300, 0x42);
    ASSERT_EQ(flash->requestDownload(downloadRequest(0x10000, image.size()))[0], 0x74);
    ASSERT_EQ(flash->transferData(blockRequest(1, image, 0, 254)), Bytes({0x76, 0x01}));

    {
        std::fstream state(directory / "download.state", std::ios::in | std::ios::out | std::ios::binary);
        state.seekp(0);
        state.put('X');
    }
    flash = std::make_unique<FlashMemory>(config);
    EXPECT_FALSE(flash->load());
    EXPECT_EQ(flash->status().state, FlashTransferState::Idle);
    ActiveFirmware active;
    EXPECT_FALSE(flash->readActiveFirmware(active));
}

TEST_F(FlashTest, ClientAdoptsEcuCheckpointAndCompletes) {
    Bytes image(600);
    for (std::size_t i = 0; i < image.size(); ++i) image[i] = static_cast<Byte>(i & 0xFF);
    ASSERT_EQ(flash->requestDownload(downloadRequest(0x10000, image.size()))[0], 0x74);
    ASSERT_EQ(flash->transferData(blockRequest(1, image, 0, 254)), Bytes({0x76, 0x01}));

    DownloadClient client;
    std::string error;
    const FlashStatus checkpoint = flash->status();
    ASSERT_TRUE(client.start(image, 0x10000, checkpoint, error)) << error;
    EXPECT_EQ(client.nextOffset(), 254U);
    EXPECT_EQ(client.nextBlockCounter(), 2);
    EXPECT_EQ(client.makeRequestDownload(), downloadRequest(0x10000, image.size()));
    ASSERT_TRUE(client.acceptRequestDownload(Bytes{0x74, 0x20, 0x01, 0x00}, error)) << error;

    while (client.nextOffset() < client.imageSize()) {
        const Bytes request = client.makeTransferData();
        const Bytes response = flash->transferData(request);
        ASSERT_TRUE(client.acceptTransferData(response, error)) << error;
    }
    ASSERT_TRUE(client.acceptTransferExit(
                    flash->requestTransferExit(client.makeTransferExit()), error)) << error;
    EXPECT_TRUE(client.complete());

    DownloadClient malformedClient;
    ASSERT_TRUE(malformedClient.start(Bytes{0x01}, 0x10000, FlashStatus{}, error)) << error;
    EXPECT_FALSE(malformedClient.acceptRequestDownload(Bytes{0x74}, error));
    EXPECT_FALSE(malformedClient.acceptRequestDownload(Bytes{0x74, 0x20}, error));

    Bytes different = image;
    different[0] ^= 0xFF;
    EXPECT_FALSE(client.start(different, 0x10000, checkpoint, error));
}

TEST_F(FlashTest, CrcUpdateMatchesOneShotAndStatusCodecChecksLength) {
    const Bytes input{'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    const std::uint32_t first = storage::crc32Update(0, input.data(), 4);
    EXPECT_EQ(storage::crc32Update(first, input.data() + 4, input.size() - 4), 0xCBF43926U);

    FlashStatus status;
    EXPECT_FALSE(decodeFlashStatus({}, status));
    EXPECT_FALSE(decodeFlashStatus(Bytes(19, 0x7F), status));
    const Bytes encoded = encodeFlashStatus(flash->status());
    ASSERT_TRUE(decodeFlashStatus(encoded, status));
    EXPECT_EQ(status.state, FlashTransferState::Idle);
}

} // namespace
} // namespace uds
