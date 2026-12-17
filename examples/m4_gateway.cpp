#include "diagnet/config.hpp"
#include "diagnet/event_loop.hpp"
#include "diagnet/logger.hpp"
#include "doip/gateway.hpp"
#include "uds/flash.hpp"

#include <filesystem>
#include <iostream>
#include <string>

namespace {
uds::Bytes asciiBytes(const std::string& text) { return uds::Bytes(text.begin(), text.end()); }
}

int main(int argc, char** argv) {
    const std::string path = argc > 1 ? argv[1] : "config/m4_gateway.ini";
    diagnet::Config config;
    if (!config.load(path)) {
        std::cerr << "Cannot load " << path << ": " << config.lastError() << '\n';
        return 1;
    }
    diagnet::Logger::instance().setLevel(diagnet::LogLevel::Info);

    // ECU-A is hosted by the gateway process. Each DoIP tester gets an
    // independent UDS session, while DID/DTC data is shared ECU state.
    uds::DidStore dids;
    uds::DtcStore dtcs;
    const uds::Bytes vin = asciiBytes(config.getString("identity", "vin", "LSVAU2180N2000001"));
    if (!uds::validVin(vin)) {
        std::cerr << "identity.vin must be a valid 17-character VIN\n";
        return 1;
    }
    dids.registerDid(0xF190, vin, true, uds::validVin);
    dids.registerDid(0xF195, asciiBytes(config.getString("identity", "software_version", "4.0.0-ECU-A")), false);
    const std::string dataDir = config.getString("storage", "data_dir", "runtime/ecu_a");
    if (!dids.load(dataDir + "/dids.bin")) {
        LOG_WARN("ECU-A DID NVM load failed: %s", dids.lastError().c_str());
    }
    dtcs.registerDtc(0x900101);
    dtcs.registerDtc(0x900102);
    dtcs.registerDtc(0xC12300);
    const std::string dtcPath = dataDir + "/dtcs.bin";
    const bool firstBoot = !std::filesystem::exists(dtcPath);
    if (!dtcs.load(dtcPath)) {
        LOG_WARN("ECU-A DTC NVM load failed: %s", dtcs.lastError().c_str());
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

    doip::GatewayConfig gatewayConfig;
    gatewayConfig.bindIp = config.getString("network", "bind_ip", "0.0.0.0");
    gatewayConfig.port = static_cast<std::uint16_t>(config.getInt("network", "port", 13400));
    gatewayConfig.maxConnections = static_cast<std::size_t>(config.getInt("network", "max_connections", 8));
    gatewayConfig.logicalAddress = static_cast<std::uint16_t>(config.getInt("doip", "gateway_address", 0));
    gatewayConfig.ethernetTarget = static_cast<std::uint16_t>(config.getInt("doip", "ethernet_target", 1));
    gatewayConfig.canTarget = static_cast<std::uint16_t>(config.getInt("doip", "can_target", 2));
    {
        const auto testerBegin = static_cast<std::uint16_t>(config.getInt("doip", "tester_address", 3712));
        const auto testerEnd = static_cast<std::uint16_t>(config.getInt("doip", "tester_address_end", testerBegin));
        gatewayConfig.testerAddresses.clear();
        for (std::uint32_t addr = testerBegin; addr <= testerEnd; ++addr) {
            gatewayConfig.testerAddresses.insert(static_cast<std::uint16_t>(addr));
        }
    }
    gatewayConfig.inactivityTimeout = std::chrono::milliseconds(config.getInt("doip", "inactivity_timeout_ms", 5000));
    gatewayConfig.aliveResponseTimeout = std::chrono::milliseconds(config.getInt("doip", "alive_response_timeout_ms", 2000));
    gatewayConfig.canResponseTimeout = std::chrono::milliseconds(config.getInt("timeouts", "can_response_ms", 1500));
    gatewayConfig.canExtendedResponseTimeout = std::chrono::milliseconds(config.getInt("timeouts", "can_extended_response_ms", 6000));
    gatewayConfig.can.interface = config.getString("can", "interface", "vcan0");
    gatewayConfig.can.requestId = static_cast<std::uint32_t>(config.getInt("can", "request_id", 2016));
    gatewayConfig.can.responseId = static_cast<std::uint32_t>(config.getInt("can", "response_id", 2024));
    gatewayConfig.can.transport.rxBlockSize = static_cast<uds::Byte>(config.getInt("isotp", "block_size", 8));
    gatewayConfig.can.transport.rxStmin = static_cast<uds::Byte>(config.getInt("isotp", "stmin", 1));
    gatewayConfig.can.transport.flowControlTimeout = std::chrono::milliseconds(config.getInt("isotp", "fc_timeout_ms", 1000));
    gatewayConfig.can.transport.consecutiveFrameTimeout = std::chrono::milliseconds(config.getInt("isotp", "cf_timeout_ms", 1000));

    uds::FlashConfig flashConfig;
    flashConfig.baseAddress = static_cast<std::uint32_t>(config.getInt("flash", "base_address", 65536));
    flashConfig.capacity = static_cast<std::uint32_t>(config.getInt("flash", "capacity", 1048576));
    flashConfig.maxBlockLength = static_cast<std::size_t>(config.getInt("flash", "max_block_length", 256));
    flashConfig.directory = dataDir + "/flash";
    uds::FlashMemory flash(flashConfig);
    if (!flash.load()) {
        LOG_WARN("ECU-A flash resume state load failed; starting idle: %s", flash.lastError().c_str());
    }

    diagnet::EventLoop loop;
    doip::Gateway gateway(loop, dids, dtcs, gatewayConfig, serverConfig, &flash);
    if (!gateway.start()) {
        std::cerr << "Gateway startup failed. Check the TCP port and vcan interface.\n";
        return 1;
    }
    loop.loop();
    gateway.stop();
    return 0;
}
