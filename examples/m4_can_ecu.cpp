#include "diagnet/config.hpp"
#include "diagnet/event_loop.hpp"
#include "diagnet/logger.hpp"
#include "isotp/endpoint.hpp"
#include "uds/server.hpp"
#include "uds/flash.hpp"

#include <filesystem>
#include <iostream>
#include <string>

namespace {
uds::Bytes asciiBytes(const std::string& text) { return uds::Bytes(text.begin(), text.end()); }
}

int main(int argc, char** argv) {
    const std::string path = argc > 1 ? argv[1] : "config/m4_can_ecu.ini";
    diagnet::Config config;
    if (!config.load(path)) {
        std::cerr << "Cannot load " << path << ": " << config.lastError() << '\n';
        return 1;
    }
    diagnet::Logger::instance().setLevel(diagnet::LogLevel::Info);

    uds::DidStore dids;
    uds::DtcStore dtcs;
    const uds::Bytes vin = asciiBytes(config.getString("identity", "vin", "LSVAU2180N2000002"));
    if (!uds::validVin(vin)) {
        std::cerr << "identity.vin must be a valid 17-character VIN\n";
        return 1;
    }
    dids.registerDid(0xF190, vin, true, uds::validVin);
    dids.registerDid(0xF195, asciiBytes(config.getString("identity", "software_version", "4.0.0-ECU-B")), false);
    const std::string dataDir = config.getString("storage", "data_dir", "runtime/ecu_b");
    if (!dids.load(dataDir + "/dids.bin")) {
        LOG_WARN("ECU-B DID NVM load failed: %s", dids.lastError().c_str());
    }
    dtcs.registerDtc(0x900101);
    dtcs.registerDtc(0x900102);
    dtcs.registerDtc(0xC12300);
    const std::string dtcPath = dataDir + "/dtcs.bin";
    const bool firstBoot = !std::filesystem::exists(dtcPath);
    if (!dtcs.load(dtcPath)) {
        LOG_WARN("ECU-B DTC NVM load failed: %s", dtcs.lastError().c_str());
    }
    if (firstBoot && config.getBool("demo", "seed_dtcs", true)) {
        dtcs.setStatus(0x900101, 0x09);
        dtcs.setStatus(0x900102, 0x08);
    }

    uds::ServerConfig serverConfig;
    serverConfig.s3Timeout = std::chrono::milliseconds(config.getInt("session", "s3_timeout_ms", 5000));
    serverConfig.p2Ms = static_cast<std::uint16_t>(config.getInt("session", "p2_ms", 50));
    serverConfig.p2StarMs = static_cast<std::uint16_t>(config.getInt("session", "p2_star_ms", 5000));
    serverConfig.security.maxAttempts = static_cast<std::uint32_t>(config.getInt("security", "max_attempts", 3));
    serverConfig.security.lockout = std::chrono::milliseconds(config.getInt("security", "lockout_ms", 10000));
    uds::FlashConfig flashConfig;
    flashConfig.baseAddress = static_cast<std::uint32_t>(config.getInt("flash", "base_address", 65536));
    flashConfig.capacity = static_cast<std::uint32_t>(config.getInt("flash", "capacity", 1048576));
    flashConfig.maxBlockLength = static_cast<std::size_t>(config.getInt("flash", "max_block_length", 256));
    flashConfig.directory = dataDir + "/flash";
    uds::FlashMemory flash(flashConfig);
    if (!flash.load()) {
        LOG_WARN("ECU-B flash resume state load failed; starting idle: %s", flash.lastError().c_str());
    }
    uds::UdsServer server(dids, dtcs, serverConfig, {}, &flash);

    isotp::Config transportConfig;
    transportConfig.rxBlockSize = static_cast<uds::Byte>(config.getInt("isotp", "block_size", 8));
    transportConfig.rxStmin = static_cast<uds::Byte>(config.getInt("isotp", "stmin", 1));
    transportConfig.flowControlTimeout = std::chrono::milliseconds(config.getInt("isotp", "fc_timeout_ms", 1000));
    transportConfig.consecutiveFrameTimeout = std::chrono::milliseconds(config.getInt("isotp", "cf_timeout_ms", 1000));

    diagnet::EventLoop loop;
    const std::uint32_t requestId = static_cast<std::uint32_t>(config.getInt("can", "request_id", 2016));
    const std::uint32_t responseId = static_cast<std::uint32_t>(config.getInt("can", "response_id", 2024));
    isotp::Endpoint endpoint(loop, responseId, requestId, transportConfig);
    endpoint.setReceiveCallback([&](const uds::Bytes& request) {
        LOG_DEBUG("ECU-B UDS request: %s", uds::hexString(request).c_str());
        const uds::Bytes response = server.handleRequest(request);
        if (!response.empty() && !endpoint.send(response)) {
            LOG_ERROR("ECU-B could not send UDS response: link busy or invalid payload");
        }
    });
    endpoint.setTxCompleteCallback([](isotp::Error error) {
        if (error != isotp::Error::None) {
            LOG_WARN("ECU-B response TX failed: %s", isotp::errorName(error));
        }
    });
    endpoint.setErrorCallback([](isotp::Direction direction, isotp::Error error,
                                 const std::string& message) {
        LOG_WARN("ECU-B ISO-TP %s error: %s (%s)",
                 direction == isotp::Direction::Rx ? "RX" : "TX",
                 message.c_str(), isotp::errorName(error));
    });
    const std::string interface = config.getString("can", "interface", "vcan0");
    if (!endpoint.open(interface)) {
        std::cerr << "Cannot open CAN endpoint: " << endpoint.lastError() << '\n';
        return 1;
    }
    loop.runEvery(std::chrono::milliseconds(100), [&] { server.onTick(); });
    LOG_INFO("M4 ECU-B ready on %s; RX=0x%03X TX=0x%03X; data=%s",
             interface.c_str(), requestId, responseId, dataDir.c_str());
    loop.loop();
    endpoint.close();
    return 0;
}
