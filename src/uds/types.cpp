#include "uds/types.hpp"

#include <iomanip>
#include <sstream>

// 字节工具
// 1.多字节整数怎样转成报文字节；2.报文字节怎样转成多字节整数
// 3.怎样构成正、负响应；4.怎样把枚举和字节转换成可读文字

namespace uds {

void appendU16(Bytes& output, std::uint16_t value) {
    // 将一个16位的整数按照大端序追加到报文末尾
    output.push_back(static_cast<Byte>(value >> 8)); // 右移8位
    output.push_back(static_cast<Byte>(value & 0xFF)); // 取低位
}

void appendU24(Bytes& output, std::uint32_t value) {
    // 将一个32位变量的低24位转换成3个字节追加到报文末尾，主要用于诊断故障码（DTC）编号
    output.push_back(static_cast<Byte>((value >> 16) & 0xFF));
    output.push_back(static_cast<Byte>((value >> 8) & 0xFF));
    output.push_back(static_cast<Byte>(value & 0xFF));
}

void appendU32(Bytes& output, std::uint32_t value) {
    // 将32位整数拆成4个大端序字节
    output.push_back(static_cast<Byte>((value >> 24) & 0xFF));
    output.push_back(static_cast<Byte>((value >> 16) & 0xFF));
    output.push_back(static_cast<Byte>((value >> 8) & 0xFF));
    output.push_back(static_cast<Byte>(value & 0xFF));
}

// 前面三个函数的逐个逆过程
std::uint16_t readU16(const Byte* data) {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(data[0]) << 8) | data[1]);
}

std::uint32_t readU24(const Byte* data) {
    return (static_cast<std::uint32_t>(data[0]) << 16) |
           (static_cast<std::uint32_t>(data[1]) << 8) | data[2];
}

std::uint32_t readU32(const Byte* data) {
    return (static_cast<std::uint32_t>(data[0]) << 24) |
           (static_cast<std::uint32_t>(data[1]) << 16) |
           (static_cast<std::uint32_t>(data[2]) << 8) | data[3];
}

// 统一构造正响应
Bytes makePositiveResponse(ServiceId service, const Bytes& payload) {
    Bytes response{static_cast<Byte>(static_cast<Byte>(service) + 0x40)}; // 把请求SID + 0x40
    response.insert(response.end(), payload.begin(), payload.end()); // 追加服务自己的payload
    return response;
}

// 统一构造三字节负响应
Bytes makeNegativeResponse(ServiceId service, Nrc nrc) {
    return Bytes{0x7F, static_cast<Byte>(service), static_cast<Byte>(nrc)}; // 即前置0x7F + 请求SID + 否定响应码
}

// 判断报文是否是三字节负响应
bool isNegativeResponse(const Bytes& response) {
    // 条件：报文长度为3，且首字节为0x7F
    return response.size() == 3 && response[0] == 0x7F;
}

// 统一获取三字节负响应的否定响应码
Nrc responseNrc(const Bytes& response) {
    // 如果是三字节负响应，则返回第三字节的否定响应码，否则返回Nrc::None
    return isNegativeResponse(response) ? static_cast<Nrc>(response[2]) : Nrc::None;
}

// 将枚举转换为可读字符串，用于日志和命令行界面（CLI）输出
const char* serviceName(Byte service) {
    switch (static_cast<ServiceId>(service)) {
        case ServiceId::DiagnosticSessionControl: return "DiagnosticSessionControl";
        case ServiceId::ClearDiagnosticInformation: return "ClearDiagnosticInformation";
        case ServiceId::ReadDTCInformation: return "ReadDTCInformation";
        case ServiceId::ReadDataByIdentifier: return "ReadDataByIdentifier";
        case ServiceId::SecurityAccess: return "SecurityAccess";
        case ServiceId::WriteDataByIdentifier: return "WriteDataByIdentifier";
        case ServiceId::RequestDownload: return "RequestDownload";
        case ServiceId::TransferData: return "TransferData";
        case ServiceId::RequestTransferExit: return "RequestTransferExit";
        case ServiceId::TesterPresent: return "TesterPresent";
        default: return "UnknownService";
    }
}

const char* nrcName(Nrc nrc) {
    switch (nrc) {
        case Nrc::None: return "None";
        case Nrc::GeneralReject: return "GeneralReject";
        case Nrc::ServiceNotSupported: return "ServiceNotSupported";
        case Nrc::SubFunctionNotSupported: return "SubFunctionNotSupported";
        case Nrc::IncorrectMessageLengthOrInvalidFormat: return "IncorrectMessageLengthOrInvalidFormat";
        case Nrc::ConditionsNotCorrect: return "ConditionsNotCorrect";
        case Nrc::RequestSequenceError: return "RequestSequenceError";
        case Nrc::RequestOutOfRange: return "RequestOutOfRange";
        case Nrc::SecurityAccessDenied: return "SecurityAccessDenied";
        case Nrc::InvalidKey: return "InvalidKey";
        case Nrc::ExceededNumberOfAttempts: return "ExceededNumberOfAttempts";
        case Nrc::RequiredTimeDelayNotExpired: return "RequiredTimeDelayNotExpired";
        case Nrc::UploadDownloadNotAccepted: return "UploadDownloadNotAccepted";
        case Nrc::TransferDataSuspended: return "TransferDataSuspended";
        case Nrc::GeneralProgrammingFailure: return "GeneralProgrammingFailure";
        case Nrc::WrongBlockSequenceCounter: return "WrongBlockSequenceCounter";
        case Nrc::ResponsePending: return "ResponsePending";
        case Nrc::ServiceNotSupportedInActiveSession: return "ServiceNotSupportedInActiveSession";
        case Nrc::SubFunctionNotSupportedInActiveSession: return "SubFunctionNotSupportedInActiveSession";
        default: return "UnknownNrc";
    }
}

// 将Bytes转换为两位大写十六进制文本
std::string hexString(const Bytes& bytes) {
    // 输出字符串流
    std::ostringstream output;
    output << std::hex << std::uppercase << std::setfill('0');
    for (const Byte byte : bytes) {
        output << std::setw(2) << static_cast<unsigned>(byte) << ' ';
    }
    return output.str();
}

} // namespace uds
