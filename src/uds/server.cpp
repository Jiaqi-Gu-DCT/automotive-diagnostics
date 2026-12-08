#include "uds/server.hpp"

#include "uds/flash.hpp"

#include <algorithm>

// M2的中枢

namespace uds {

// DID和DTC是ECU的共享数据，每条连接都应该拥有独立的安全状态
UdsServer::UdsServer(DidStore& dids, DtcStore& dtcs, ServerConfig config,
                     SecurityAccess::SeedGenerator seedGenerator, FlashMemory* flash)
    : dids_(dids), dtcs_(dtcs), config_(config),
      security_(config.security, std::move(seedGenerator)), flash_(flash) {}

// 协议核心总入口：处理请求
Bytes UdsServer::handleRequest(const Bytes& request, TimePoint now) {
    if (request.empty() || request.size() > kMaxUdsPayload) { // 空请求或超过最大长度
        return {};
    }
    // 检查S3是否超时
    // 若诊断仪在超时后发送请求，将退回至默认会话，然后处理之
    expireSessionIfNeeded(now);
    lastActivity_ = now; // 刷新活跃时间
    const auto service = static_cast<ServiceId>(request[0]);
    // 按照SID进行分派处理
    switch (service) {
        case ServiceId::DiagnosticSessionControl:// 0x10，切换会话
            return handleSessionControl(request); 
        case ServiceId::SecurityAccess: // 0x27，安全访问（解锁）
            return handleSecurityAccess(request, now); 
        case ServiceId::ReadDataByIdentifier: // 0x22，按DID读数据
            return handleReadDid(request);
        case ServiceId::WriteDataByIdentifier: // 0x2E，按DID写数据
            return handleWriteDid(request);
        case ServiceId::ReadDTCInformation: // 0x19，读故障码
            return handleReadDtc(request);
        case ServiceId::ClearDiagnosticInformation: // 0x14，清故障码
            return handleClearDtc(request);
        case ServiceId::RequestDownload: // 0x34，请求下载
            return handleRequestDownload(request);
        case ServiceId::TransferData: // 0x36，传输固件块
            return handleTransferData(request);
        case ServiceId::RequestTransferExit: // 0x37，结束传输并校验
            return handleRequestTransferExit(request);
        case ServiceId::TesterPresent: // 0x3E，保持会话
            return handleTesterPresent(request);
        default:
            // 三字节负响应：NRC:0x11
            return makeNegativeResponse(service, Nrc::ServiceNotSupported); 
    }
}

// 外部周期调用，触发S3检查
void UdsServer::onTick(TimePoint now) {
    expireSessionIfNeeded(now);
}

// 按需失效会话
void UdsServer::expireSessionIfNeeded(TimePoint now) {
    // 会话不是默认会话，且当前已超时
    if (session_ != Session::Default && now - lastActivity_ >= config_.s3Timeout) {
        session_ = Session::Default; // 设定为默认会话
        security_.resetForSessionChange(); // 复位安全状态
        ++sessionTimeouts_; // 测试与观测
    }
}

// 0x10：处理会话请求，例子：10 02（正常回复）； 10 82（抑制正响应）
Bytes UdsServer::handleSessionControl(const Bytes& request) {
    if (request.size() != 2) { // 必须携带子服务：诊断会话，故为两字节
        return makeNegativeResponse(ServiceId::DiagnosticSessionControl,
                                    Nrc::IncorrectMessageLengthOrInvalidFormat);
    }
    const bool suppress = (request[1] & kSuppressPositiveResponseBit) != 0; // 抑制位（1/0）：是否抑制正响应
    const Byte requested = request[1] & ~kSuppressPositiveResponseBit; // 真实的会话编号
    const Session next = static_cast<Session>(requested);

    // 检查会话是否支持
    if (next != Session::Default && next != Session::Programming && next != Session::Extended) {
        return makeNegativeResponse(ServiceId::DiagnosticSessionControl, Nrc::SubFunctionNotSupported);
    }

    // 编程会话，且必须（当前是扩展会话，且已解锁）
    if (next == Session::Programming && (!inExtendedSession() || !security_.unlocked())) {
        return makeNegativeResponse(ServiceId::DiagnosticSessionControl, Nrc::SecurityAccessDenied);
    }

    // 切换会话，并且清空安全状态
    session_ = next;
    security_.resetForSessionChange();

    // 构造正响应：SID 子功能 P2 P2* 
    Bytes payload{requested}; // 子功能
    appendU16(payload, config_.p2Ms); //P2
    // P2*的线上单位是10ms，防止非法值
    appendU16(payload, static_cast<std::uint16_t>(std::max<std::uint16_t>(1, config_.p2StarMs / 10)));

    if (suppress) {
        return {}; // 若正响应抑制，则不回应
    }

    // 构造正响应的最后一步
    return makePositiveResponse(ServiceId::DiagnosticSessionControl, payload);
}

// 0x27：处理安全访问（顺序：先请求seed，再发送key）
Bytes UdsServer::handleSecurityAccess(const Bytes& request, TimePoint now) {
    // 必须是扩展会话
    if (!inExtendedSession()) {
        return makeNegativeResponse(ServiceId::SecurityAccess, Nrc::ServiceNotSupportedInActiveSession);
    }
    // 必须满足最小长度（保证request[1]是可访问的）
    if (request.size() < 2) {
        return makeNegativeResponse(ServiceId::SecurityAccess,
                                    Nrc::IncorrectMessageLengthOrInvalidFormat);
    }
    const bool suppress = (request[1] & kSuppressPositiveResponseBit) != 0;
    const Byte subFunction = request[1] & ~kSuppressPositiveResponseBit;

    // 严格按照顺序
    // requestSeed 0x01 请求种子
    if (subFunction == 0x01) {
        // 27 01；27 81只能是两个字节
        if (request.size() != 2) {
            return makeNegativeResponse(ServiceId::SecurityAccess,
                                        Nrc::IncorrectMessageLengthOrInvalidFormat);
        }
        const auto result = security_.requestSeed(subFunction, now); // 正确的话 返回Result{Nrc::None, seed_}
        if (result.nrc != Nrc::None) {// 请求种子过程出错了
            return makeNegativeResponse(ServiceId::SecurityAccess, result.nrc);
        }

        // 正响应格式：SID 子功能（01） 种子（4字节）
        Bytes payload{subFunction};
        appendU32(payload, result.seed);
        return suppress ? Bytes{} : makePositiveResponse(ServiceId::SecurityAccess, payload);
    }

    // sendKey 0x02 发送密钥
    if (subFunction == 0x02) {
        // 27 02 +四字节种子 必须是六字节
        if (request.size() != 6) {
            return makeNegativeResponse(ServiceId::SecurityAccess,
                                        Nrc::IncorrectMessageLengthOrInvalidFormat);
        }
        const Nrc result = security_.submitKey(subFunction, readU32(request.data() + 2), now);
        if (result != Nrc::None) {
            return makeNegativeResponse(ServiceId::SecurityAccess, result);
        }
        // 成功的响应中 只有子功能 67 02
        return suppress ? Bytes{} : makePositiveResponse(ServiceId::SecurityAccess, Bytes{subFunction});
    }
    return makeNegativeResponse(ServiceId::SecurityAccess, Nrc::SubFunctionNotSupported);
}

// 0x22，处理读DID
Bytes UdsServer::handleReadDid(const Bytes& request) {
    // 长度检查：至少包含一字节SID和两字节DID，并且长度肯定为奇数（1+2n）字节
    if (request.size() < 3 || request.size() % 2 == 0) {
        return makeNegativeResponse(ServiceId::ReadDataByIdentifier,
                                    Nrc::IncorrectMessageLengthOrInvalidFormat);
    }
    // DID的数量
    const std::size_t count = (request.size() - 1) / 2;
    if (count > config_.maxDidsPerRead) { // 超出单次阅读上限
        return makeNegativeResponse(ServiceId::ReadDataByIdentifier, Nrc::RequestOutOfRange);
    }
    Bytes payload;
    for (std::size_t i = 0; i < count; ++i) {
        // 跳过SID
        const std::uint16_t did = readU16(request.data() + 1 + i * 2);
        appendU16(payload, did);
        if (did == kFlashStatusDid && flash_ != nullptr) {
            const Bytes record = encodeFlashStatus(flash_->status());
            payload.insert(payload.end(), record.begin(), record.end());
            continue;
        }
        Bytes value;
        if (!dids_.read(did, value)) { // 任一个DID读取失败则整个请求失败
            return makeNegativeResponse(ServiceId::ReadDataByIdentifier, Nrc::RequestOutOfRange);
        }
        // value是已存在的DID对应值

        payload.insert(payload.end(), value.begin(), value.end());
    }
    // 正响应格式：62 payload（did1 value1, ...., didn valuen）
    return makePositiveResponse(ServiceId::ReadDataByIdentifier, payload);
}

// 0x2E，处理写DID
Bytes UdsServer::handleWriteDid(const Bytes& request) {
    // 必须是扩展会话
    if (!inExtendedSession()) {
        return makeNegativeResponse(ServiceId::WriteDataByIdentifier,
                                    Nrc::ServiceNotSupportedInActiveSession);
    }
    // 必须已经解锁
    if (!security_.unlocked()) {
        return makeNegativeResponse(ServiceId::WriteDataByIdentifier, Nrc::SecurityAccessDenied);
    }
    // 请求格式：SID（1字节） DID（2字节） Value（至少1字节）
    if (request.size() < 4) {
        return makeNegativeResponse(ServiceId::WriteDataByIdentifier,
                                    Nrc::IncorrectMessageLengthOrInvalidFormat);
    }
    const std::uint16_t did = readU16(request.data() + 1);
    const Bytes value(request.begin() + 3, request.end());

    const Nrc result = dids_.write(did, value);
    if (result != Nrc::None) { // 写失败
        return makeNegativeResponse(ServiceId::WriteDataByIdentifier, result);
    }
    // 正响应格式：6E（SID） DID（2字节）
    return makePositiveResponse(ServiceId::WriteDataByIdentifier, Bytes{request[1], request[2]});
}

// 0x19，处理读故障码
Bytes UdsServer::handleReadDtc(const Bytes& request) {
    // 不能是编程会话
    if (session_ == Session::Programming) {
        return makeNegativeResponse(ServiceId::ReadDTCInformation,
                                    Nrc::ServiceNotSupportedInActiveSession);
    }
    // 必须三字节： 19 <sub> <mark>
    if (request.size() != 3) {
        return makeNegativeResponse(ServiceId::ReadDTCInformation,
                                    Nrc::IncorrectMessageLengthOrInvalidFormat);
    }

    const Byte subFunction = request[1]; // 子功能
    const Byte mask = request[2]; // 用于过滤关心的状态位
    Bytes payload{subFunction, kDtcStatusAvailabilityMask}; 
    if (subFunction == 0x01) { // 子功能：报数量(DTC中关心的状态触发数量)
        payload.push_back(kDtcFormatIdentifierIso14229);
        appendU16(payload, static_cast<std::uint16_t>(dtcs_.countByMask(mask)));
        // 正响应格式：59 01 FF 01 <count(2字节)>
    } else if (subFunction == 0x02) { // 子功能：按状态过滤报DTC列表
        for (const auto& record : dtcs_.reportByMask(mask)) {
            appendU24(payload, record.code); // 3字节故障码
            payload.push_back(record.status); // 1字节状态码
        // 正响应格式：59 02 FF [<DTC(3)> <status(1)>] × N
        }
    } else if (subFunction == 0x0A) { // 子功能：报所有支持的DTC（不过滤状态）
        for (const auto& record : dtcs_.reportSupported()) {
            appendU24(payload, record.code);
            payload.push_back(record.status);
        }
    } else {
        return makeNegativeResponse(ServiceId::ReadDTCInformation, Nrc::SubFunctionNotSupported);
    }
    return makePositiveResponse(ServiceId::ReadDTCInformation, payload);
}

// 0x14，处理清故障码
Bytes UdsServer::handleClearDtc(const Bytes& request) {
    // 必须为扩展会话
    if (!inExtendedSession()) {
        return makeNegativeResponse(ServiceId::ClearDiagnosticInformation,
                                    Nrc::ServiceNotSupportedInActiveSession);
    }
    // 必须已解锁
    if (!security_.unlocked()) {
        return makeNegativeResponse(ServiceId::ClearDiagnosticInformation, Nrc::SecurityAccessDenied);
    }
    // SID(1字节) groupOfDTC(3字节)
    if (request.size() != 4) {
        return makeNegativeResponse(ServiceId::ClearDiagnosticInformation,
                                    Nrc::IncorrectMessageLengthOrInvalidFormat);
    }
    if (!dtcs_.clear(readU24(request.data() + 1))) {
        return makeNegativeResponse(ServiceId::ClearDiagnosticInformation, Nrc::GeneralReject);
    }
    return makePositiveResponse(ServiceId::ClearDiagnosticInformation);
}

// M3刷写服务只允许在编程会话执行。
// 进入编程会话前，M2已强制完成扩展会话与安全解锁；进入后安全位按原规则复位。
Bytes UdsServer::handleRequestDownload(const Bytes& request) {
    if (flash_ == nullptr) {
        return makeNegativeResponse(ServiceId::RequestDownload, Nrc::ServiceNotSupported);
    }
    if (session_ != Session::Programming) {
        return makeNegativeResponse(ServiceId::RequestDownload,
                                    Nrc::ServiceNotSupportedInActiveSession);
    }
    return flash_->requestDownload(request);
}

Bytes UdsServer::handleTransferData(const Bytes& request) {
    if (flash_ == nullptr) {
        return makeNegativeResponse(ServiceId::TransferData, Nrc::ServiceNotSupported);
    }
    if (session_ != Session::Programming) {
        return makeNegativeResponse(ServiceId::TransferData,
                                    Nrc::ServiceNotSupportedInActiveSession);
    }
    return flash_->transferData(request);
}

Bytes UdsServer::handleRequestTransferExit(const Bytes& request) {
    if (flash_ == nullptr) {
        return makeNegativeResponse(ServiceId::RequestTransferExit, Nrc::ServiceNotSupported);
    }
    if (session_ != Session::Programming) {
        return makeNegativeResponse(ServiceId::RequestTransferExit,
                                    Nrc::ServiceNotSupportedInActiveSession);
    }
    return flash_->requestTransferExit(request);
}

// 0x3E，处理保持会话
// 只有一个子功能：0x00
Bytes UdsServer::handleTesterPresent(const Bytes& request) {
    // 3E <sub>（3E 00/80）
    if (request.size() != 2) {
        return makeNegativeResponse(ServiceId::TesterPresent,
                                    Nrc::IncorrectMessageLengthOrInvalidFormat);
    }
    const bool suppress = (request[1] & kSuppressPositiveResponseBit) != 0;
    if ((request[1] & ~kSuppressPositiveResponseBit) != 0) {
        return makeNegativeResponse(ServiceId::TesterPresent, Nrc::SubFunctionNotSupported);
    }
    return suppress ? Bytes{} : makePositiveResponse(ServiceId::TesterPresent, Bytes{0x00});
    // 7E 00
}

} // namespace uds
