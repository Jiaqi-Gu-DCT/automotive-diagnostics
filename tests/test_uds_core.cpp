#include "uds/server.hpp"

#include <gtest/gtest.h>

#include <memory>

namespace uds {
namespace {

Bytes ascii(const std::string& text) { return Bytes(text.begin(), text.end()); }

class UdsCoreTest : public ::testing::Test {
protected:
    UdsCoreTest() {
        server = std::make_unique<UdsServer>(dids, dtcs, config, [] { return 0x12345678U; });
        dids.registerDid(0xF190, ascii("LSVAU2180N2000001"), true, validVin);
        dids.registerDid(0xF195, ascii("2.4.0-M2"), false);
        dtcs.registerDtc(0x900101);
        dtcs.registerDtc(0x900102);
        dtcs.registerDtc(0xC12300);
        now = std::chrono::steady_clock::now();
    }

    Bytes request(const Bytes& bytes) { return server->handleRequest(bytes, now); }
    void enterExtended() {
        ASSERT_EQ(request({0x10, 0x03})[0], 0x50);
        ASSERT_EQ(server->session(), Session::Extended);
    }
    void unlock() {
        enterExtended();
        const Bytes seedResponse = request({0x27, 0x01});
        ASSERT_EQ(seedResponse.size(), 6U);
        ASSERT_EQ(readU32(seedResponse.data() + 2), 0x12345678U);
        Bytes key{0x27, 0x02};
        appendU32(key, SecurityAccess::computeKey(0x12345678U));
        ASSERT_EQ(request(key), Bytes({0x67, 0x02}));
        ASSERT_TRUE(server->securityUnlocked());
    }

    DidStore dids;
    DtcStore dtcs;
    ServerConfig config;
    std::unique_ptr<UdsServer> server;
    TimePoint now;
};

TEST_F(UdsCoreTest, ReadsSingleAndMultipleDids) {
    const Bytes vin = request({0x22, 0xF1, 0x90});
    ASSERT_EQ(vin.size(), 20U);
    EXPECT_EQ(vin[0], 0x62);
    EXPECT_EQ(readU16(vin.data() + 1), 0xF190);
    EXPECT_EQ(Bytes(vin.begin() + 3, vin.end()), ascii("LSVAU2180N2000001"));

    const Bytes both = request({0x22, 0xF1, 0x90, 0xF1, 0x95});
    ASSERT_GE(both.size(), 30U);
    EXPECT_EQ(both[0], 0x62);
    EXPECT_EQ(readU16(both.data() + 1), 0xF190);
    EXPECT_EQ(readU16(both.data() + 20), 0xF195);
}

TEST_F(UdsCoreTest, RejectsMalformedAndUnsupportedRequests) {
    // 固定 ISO 14229 码值，防止两个会话相关 NRC 再次写反。
    EXPECT_EQ(static_cast<Byte>(Nrc::SubFunctionNotSupportedInActiveSession), 0x7E);
    EXPECT_EQ(static_cast<Byte>(Nrc::ServiceNotSupportedInActiveSession), 0x7F);
    EXPECT_EQ(request({0x99}), makeNegativeResponse(static_cast<ServiceId>(0x99), Nrc::ServiceNotSupported));
    EXPECT_EQ(request({0x22, 0xF1}), makeNegativeResponse(ServiceId::ReadDataByIdentifier,
                                                          Nrc::IncorrectMessageLengthOrInvalidFormat));
    EXPECT_EQ(request({0x22, 0x12, 0x34}), makeNegativeResponse(ServiceId::ReadDataByIdentifier,
                                                                Nrc::RequestOutOfRange));
    EXPECT_EQ(request({0x10, 0x04}), makeNegativeResponse(ServiceId::DiagnosticSessionControl,
                                                          Nrc::SubFunctionNotSupported));
}

TEST_F(UdsCoreTest, EnforcesSessionAndSecurityBeforeWriting) {
    // 7F=负响应SID，2E=原请求SID，最后的7F=当前会话不支持该服务。
    EXPECT_EQ(request({0x2E, 0xF1, 0x90, 'A'}), Bytes({0x7F, 0x2E, 0x7F}));
    enterExtended();
    EXPECT_EQ(request({0x2E, 0xF1, 0x90, 'A'}),
              makeNegativeResponse(ServiceId::WriteDataByIdentifier, Nrc::SecurityAccessDenied));
}

TEST_F(UdsCoreTest, PerformsSeedKeySequenceAndValidatesVin) {
    enterExtended();
    EXPECT_EQ(request({0x27, 0x02, 0, 0, 0, 0}),
              makeNegativeResponse(ServiceId::SecurityAccess, Nrc::RequestSequenceError));
    const Bytes wrongKeyResponse = request({0x27, 0x02, 0, 0, 0, 0});
    EXPECT_EQ(responseNrc(wrongKeyResponse), Nrc::RequestSequenceError);

    const Bytes seedResponse = request({0x27, 0x01});
    ASSERT_EQ(seedResponse.size(), 6U);
    EXPECT_EQ(request({0x27, 0x02, 0, 0, 0, 0}),
              makeNegativeResponse(ServiceId::SecurityAccess, Nrc::InvalidKey));
    ASSERT_EQ(request({0x27, 0x01})[0], 0x67);
    Bytes key{0x27, 0x02};
    appendU32(key, SecurityAccess::computeKey(0x12345678U));
    EXPECT_EQ(request(key), Bytes({0x67, 0x02}));

    const Bytes newVin = ascii("LSVAU2180N2000002");
    Bytes write{0x2E, 0xF1, 0x90};
    write.insert(write.end(), newVin.begin(), newVin.end());
    EXPECT_EQ(request(write), Bytes({0x6E, 0xF1, 0x90}));
    const Bytes readBack = request({0x22, 0xF1, 0x90});
    EXPECT_EQ(Bytes(readBack.begin() + 3, readBack.end()), newVin);

    Bytes invalid{0x2E, 0xF1, 0x90};
    const Bytes shortVin = ascii("SHORT");
    invalid.insert(invalid.end(), shortVin.begin(), shortVin.end());
    EXPECT_EQ(request(invalid), makeNegativeResponse(ServiceId::WriteDataByIdentifier, Nrc::RequestOutOfRange));
    EXPECT_EQ(request({0x2E, 0xF1, 0x95, 'X'}),
              makeNegativeResponse(ServiceId::WriteDataByIdentifier, Nrc::RequestOutOfRange));
}

TEST_F(UdsCoreTest, SessionChangeResetsSecurity) {
    unlock();
    EXPECT_EQ(request({0x10, 0x01})[0], 0x50);
    EXPECT_FALSE(server->securityUnlocked());
    enterExtended();
    EXPECT_EQ(request({0x14, 0xFF, 0xFF, 0xFF}),
              makeNegativeResponse(ServiceId::ClearDiagnosticInformation, Nrc::SecurityAccessDenied));
}

TEST_F(UdsCoreTest, LocksOutAfterFailuresAndDoesNotBypassBySessionSwitch) {
    config.security.maxAttempts = 3;
    config.security.lockout = std::chrono::milliseconds(10000);
    // Rebuild because SecurityConfig is copied into the security state machine.
    server = std::make_unique<UdsServer>(dids, dtcs, config, [] { return 0x12345678U; });
    enterExtended();
    for (int attempt = 0; attempt < 3; ++attempt) {
        ASSERT_EQ(request({0x27, 0x01})[0], 0x67);
        const Bytes response = request({0x27, 0x02, 0, 0, 0, 0});
        EXPECT_EQ(responseNrc(response), attempt == 2 ? Nrc::ExceededNumberOfAttempts : Nrc::InvalidKey);
    }
    EXPECT_EQ(request({0x27, 0x01}),
              makeNegativeResponse(ServiceId::SecurityAccess, Nrc::RequiredTimeDelayNotExpired));
    request({0x10, 0x01});
    enterExtended();
    EXPECT_EQ(request({0x27, 0x01}),
              makeNegativeResponse(ServiceId::SecurityAccess, Nrc::RequiredTimeDelayNotExpired));
    now += std::chrono::milliseconds(10001);
    enterExtended();
    EXPECT_EQ(request({0x27, 0x01})[0], 0x67);
}

TEST_F(UdsCoreTest, TesterPresentRefreshesS3AndQuietModeSuppressesResponse) {
    config.s3Timeout = std::chrono::milliseconds(100);
    server = std::make_unique<UdsServer>(dids, dtcs, config, [] { return 0x12345678U; });
    enterExtended();
    server->onTick(now + std::chrono::milliseconds(60));
    EXPECT_EQ(server->session(), Session::Extended);
    EXPECT_TRUE(server->handleRequest({0x3E, 0x80}, now + std::chrono::milliseconds(60)).empty());
    server->onTick(now + std::chrono::milliseconds(140));
    EXPECT_EQ(server->session(), Session::Extended);
    server->onTick(now + std::chrono::milliseconds(161));
    EXPECT_EQ(server->session(), Session::Default);
    EXPECT_EQ(server->sessionTimeoutCount(), 1U);
    EXPECT_EQ(request({0x3E, 0x00}), Bytes({0x7E, 0x00}));
}

TEST_F(UdsCoreTest, ProgrammingSessionRequiresExtendedSessionAndSecurity) {
    EXPECT_EQ(request({0x10, 0x02}),
              makeNegativeResponse(ServiceId::DiagnosticSessionControl, Nrc::SecurityAccessDenied));
    unlock();
    const Bytes response = request({0x10, 0x02});
    ASSERT_EQ(response[0], 0x50);
    EXPECT_EQ(server->session(), Session::Programming);
    EXPECT_FALSE(server->securityUnlocked());
}

TEST_F(UdsCoreTest, ReportsFiltersAndClearsDtcs) {
    dtcs.setStatus(0x900101, 0x09);
    dtcs.setStatus(0x900102, 0x08);
    const Bytes count = request({0x19, 0x01, 0x08});
    ASSERT_EQ(count, Bytes({0x59, 0x01, 0xFF, 0x01, 0x00, 0x02}));
    const Bytes active = request({0x19, 0x02, 0x01});
    ASSERT_EQ(active.size(), 7U);
    EXPECT_EQ(readU24(active.data() + 3), 0x900101U);
    EXPECT_EQ(active[6], 0x09);
    const Bytes supported = request({0x19, 0x0A, 0x00});
    EXPECT_EQ(supported.size(), 3 + 3 * 4);

    EXPECT_EQ(request({0x14, 0xFF, 0xFF, 0xFF}),
              makeNegativeResponse(ServiceId::ClearDiagnosticInformation, Nrc::ServiceNotSupportedInActiveSession));
    unlock();
    EXPECT_EQ(request({0x14, 0xFF, 0xFF, 0xFF}), Bytes({0x54}));
    EXPECT_EQ(dtcs.activeCount(), 0U);
    EXPECT_EQ(request({0x19, 0x02, 0xFF}), Bytes({0x59, 0x02, 0xFF}));
}

} // namespace
} // namespace uds
