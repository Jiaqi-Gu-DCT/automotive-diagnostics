#include "diagnet/config.hpp"
#include "diagnet/event_loop.hpp"
#include "diagnet/logger.hpp"
#include "uds/tcp_server.hpp"
#include "uds/flash.hpp"

#include <filesystem>
#include <iostream>
#include <string>

namespace {

uds::Bytes asciiBytes(const std::string& text) {
    return uds::Bytes(text.begin(), text.end());
}

} // namespace

int main(int argc, char** argv) {
    const std::string configPath = argc > 1 ? argv[1] : "config/m2_ecu.ini";
    diagnet::Config config;
    if (!config.load(configPath)) {
        std::cerr << "Cannot load " << configPath << ": " << config.lastError() << '\n';
        return 1;
    }

    diagnet::Logger::instance().setLevel(diagnet::LogLevel::Info);
    uds::DidStore dids;
    uds::DtcStore dtcs;
    const std::string vin = config.getString("identity", "vin", "LSVAU2180N2000001");
    const uds::Bytes vinBytes = asciiBytes(vin);
    if (!uds::validVin(vinBytes)) {
        std::cerr << "identity.vin must be a valid 17-character VIN\n";
        return 1;
    }
    dids.registerDid(0xF190, vinBytes, true, uds::validVin);
    dids.registerDid(0xF195, asciiBytes(config.getString("identity", "software_version", "2.4.0-M2")), false);

    const std::string dataDir = config.getString("storage", "data_dir", "runtime/ecu0");
    const std::string didPath = dataDir + "/dids.bin";
    const std::string dtcPath = dataDir + "/dtcs.bin";
    if (!dids.load(didPath)) {
        LOG_WARN("DID NVM load failed, using validated defaults: %s", dids.lastError().c_str());
    }

    dtcs.registerDtc(0x900101); // Simulated throttle actuator fault.
    dtcs.registerDtc(0x900102); // Simulated throttle sensor supply fault.
    dtcs.registerDtc(0xC12300); // Simulated wheel-speed sensor fault.
    const bool firstDtcBoot = !std::filesystem::exists(dtcPath);
    if (!dtcs.load(dtcPath)) {
        LOG_WARN("DTC NVM load failed, retaining registered defaults: %s", dtcs.lastError().c_str());
    }
    if (firstDtcBoot && config.getBool("demo", "seed_dtcs", true)) {
        dtcs.setStatus(0x900101, 0x09); // testFailed + confirmedDTC
        dtcs.setStatus(0x900102, 0x08); // confirmedDTC
        LOG_INFO("Seeded two demo DTCs on first boot");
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
        LOG_WARN("Flash resume state load failed; starting idle: %s", flash.lastError().c_str());
    }

    diagnet::EventLoop loop;
    uds::UdsTcpServer server(loop, dids, dtcs,
                             config.getString("network", "bind_ip", "0.0.0.0"),
                             static_cast<std::uint16_t>(config.getInt("network", "port", 13400)),
                             serverConfig,
                             static_cast<std::size_t>(config.getInt("network", "max_connections", 8)),
                             {}, &flash);
    server.start();
    if (server.localPort() == 0) {
        return 1;
    }
    LOG_INFO("M2 virtual ECU listening on %s:%u; S3=%lld ms; data=%s",
             config.getString("network", "bind_ip", "0.0.0.0").c_str(), server.localPort(),
             static_cast<long long>(serverConfig.s3Timeout.count()), dataDir.c_str());
    loop.loop();
    server.stop();
    return 0;
}
