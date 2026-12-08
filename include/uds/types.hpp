#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace uds {

using Byte = std::uint8_t;
using Bytes = std::vector<Byte>;
using TimePoint = std::chrono::steady_clock::time_point;

enum class ServiceId : Byte { // UDS服务ID
    DiagnosticSessionControl = 0x10, // 切换会话
    ClearDiagnosticInformation = 0x14, // 清故障码
    ReadDTCInformation = 0x19, // 读故障码
    ReadDataByIdentifier = 0x22, // 按DID读数据
    SecurityAccess = 0x27, // 安全访问（解锁）
    WriteDataByIdentifier = 0x2E, // 按DID写数据
    RequestDownload = 0x34, // 请求下载
    TransferData = 0x36, // 传输数据块
    RequestTransferExit = 0x37, // 结束数据传输
    TesterPresent = 0x3E, // 保持会话
};

enum class Nrc : Byte { // 否定响应码
    None = 0x00,
    GeneralReject = 0x10,
    ServiceNotSupported = 0x11,
    SubFunctionNotSupported = 0x12,
    IncorrectMessageLengthOrInvalidFormat = 0x13,
    ConditionsNotCorrect = 0x22,
    RequestSequenceError = 0x24,
    RequestOutOfRange = 0x31,
    SecurityAccessDenied = 0x33,
    InvalidKey = 0x35,
    ExceededNumberOfAttempts = 0x36,
    RequiredTimeDelayNotExpired = 0x37,
    UploadDownloadNotAccepted = 0x70,
    TransferDataSuspended = 0x71,
    GeneralProgrammingFailure = 0x72,
    WrongBlockSequenceCounter = 0x73,
    ResponsePending = 0x78,
    SubFunctionNotSupportedInActiveSession = 0x7E, // 当前会话不支持该子功能
    ServiceNotSupportedInActiveSession = 0x7F, // 当前会话不支持该服务
};

enum class Session : Byte { // 诊断会话：默认、编程、扩展
    Default = 0x01,
    Programming = 0x02,
    Extended = 0x03,
};

constexpr Byte kSuppressPositiveResponseBit = 0x80; // 正响应抑制位（要不要回复正响应？最高位为1）
constexpr Byte kDtcStatusAvailabilityMask = 0xFF; // 状态可用性掩码：ECU支持全部8个状态位
constexpr Byte kDtcFormatIdentifierIso14229 = 0x01; // 格式标识符
constexpr std::size_t kMaxUdsPayload = 4095;

void appendU16(Bytes& output, std::uint16_t value);
void appendU24(Bytes& output, std::uint32_t value);
void appendU32(Bytes& output, std::uint32_t value);
std::uint16_t readU16(const Byte* data);
std::uint32_t readU24(const Byte* data);
std::uint32_t readU32(const Byte* data);

Bytes makePositiveResponse(ServiceId service, const Bytes& payload = {});
Bytes makeNegativeResponse(ServiceId service, Nrc nrc);
bool isNegativeResponse(const Bytes& response);
Nrc responseNrc(const Bytes& response);
const char* serviceName(Byte service);
const char* nrcName(Nrc nrc);
std::string hexString(const Bytes& bytes);

} // namespace uds
