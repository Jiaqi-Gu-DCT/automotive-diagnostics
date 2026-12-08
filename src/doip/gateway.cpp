#include "doip/gateway.hpp"

#include "diagnet/logger.hpp"

#include <algorithm>
#include <utility>

// 接收多个DoIP tester的TCP连接；根据目标逻辑地址，把请求交给进程内的ECU-A，或者通过CanWorker转发给CAN上的ECU-B
// 同时管理ACK、在途请求、超时、Alive Check和断线清理

namespace doip {

// 组合M1、M2、CanWorker
// 网关在DoIP侧是TCP服务端
Gateway::Gateway(diagnet::EventLoop& loop, uds::DidStore& dids, uds::DtcStore& dtcs,
                 GatewayConfig config, uds::ServerConfig serverConfig, uds::FlashMemory* flash)
    : loop_(loop), dids_(dids), dtcs_(dtcs), config_(std::move(config)),
      serverConfig_(serverConfig), flash_(flash), transport_(loop, config_.bindIp, config_.port) {
    transport_.setConnectionCallback([this](const diagnet::TcpConnectionPtr& connection) {
        onConnection(connection); // 新TCP连接或连接关闭
    });
    transport_.setMessageCallback([this](const diagnet::TcpConnectionPtr& connection,
                                        diagnet::Buffer* input) {
        onMessage(connection, input); // TCP收到数据
    });
}

Gateway::~Gateway() {
    stop(); // 确保定时器、TCP、Peer和CAN工作线程都被清理
}

// 启动TCP、CAN和周期任务
bool Gateway::start() {
    if (started_) {
        return true; // 防止重复启动
    }
    transport_.start(); // bind&listen，启动TCP Server
    if (transport_.localPort() == 0) { // 监听失败
        return false;
    }
    if (!canWorker_.start( // 启动CanWorker
            loop_, config_.can,
            [this](const uds::Bytes& payload) { onCanResponse(payload); }, // 接收回调
            [this](bool success, const std::string& message) { onCanTxComplete(success, message); }, // TX传送回调
            // 错误回调
            [this](const std::string& message) { onCanError(message); })) {  // 如果CanWorker启动失败
        // 即使只使用ECU-A，Gateway启动时也必须成功打开CAN接口
        LOG_ERROR("Cannot start CAN worker on %s", config_.can.interface.c_str());
        transport_.stop();
        return false;
    }
    started_ = true; // TCP CanWorker全部启动成功，则Gateway启动成功
    housekeepingTimer_ = loop_.runEvery(std::chrono::milliseconds(100),
                                        [this] { handleHousekeeping(); }); // 周期定时器：100ms启动一次，执行handleHousekeeping()
    LOG_INFO("DoIP gateway listening on TCP %u; ECU-A=0x%04X, ECU-B=0x%04X via %s",
             transport_.localPort(), config_.ethernetTarget, config_.canTarget,
             config_.can.interface.c_str()); 
    return true;
}

// 停止序：取消housekeeping定时器；清楚CAN在途路由和超时定时器；停止TCP Server；清空peers_；停止并join CanWorker
void Gateway::stop() {
    if (housekeepingTimer_ != 0) {
        loop_.cancelTimer(housekeepingTimer_);
        housekeepingTimer_ = 0;
    }
    clearCanPending();
    started_ = false; // 设为false后，即使迟到的CAN响应任务进入，也会被忽略
    transport_.stop();
    peers_.clear();
    canWorker_.stop();
}

// Peer的创建与销毁
void Gateway::onConnection(const diagnet::TcpConnectionPtr& connection) {
    if (!connection->connected()) { // TCP连接关闭
        if (canPending_ && canPending_->testerFd == connection->fd()) {
            clearCanPending(); // 清除在途路由
        }
        peers_.erase(connection->fd()); // 再删除Peer
        LOG_INFO("DoIP tester disconnected fd=%d", connection->fd());
        return;
    }
    if (!started_ || peers_.size() >= config_.maxConnections) { // Gateway未完全启动或超限
        connection->forceClose();
        return;
    }
    peers_[connection->fd()] = std::make_unique<Peer>(connection, dids_, dtcs_, serverConfig_, flash_); // 每个TCP连接都有自己独立的Peer
    LOG_INFO("DoIP tester connected fd=%d from %s:%u", connection->fd(),
             connection->peerIp().c_str(), connection->peerPort());
}

// TCP连接收到消息，每条连接独立解码之
void Gateway::onMessage(const diagnet::TcpConnectionPtr& connection, diagnet::Buffer* input) {
    // 找到对应的Peer
    const auto it = peers_.find(connection->fd());
    if (it == peers_.end()) {
        return;
    }
    Peer& peer = *it->second;
    if (peer.closing) {
        input->retrieveAll(); // closing状态直接丢弃输入
        return;
    }
    std::vector<Message> messages;
    const DecodeError error = peer.decoder.push(*input, messages); // 用该Peer自己的Decoder解码出DoIP信息
    if (error != DecodeError::None) {
        // 出现错误后，发送NACK后进入关闭流程
        ++stats_.protocolErrors;
        sendGenericNack(peer, error == DecodeError::PayloadTooLarge
                                  ? GenericNackCode::MessageTooLarge
                                  : GenericNackCode::IncorrectPatternFormat, true);
        return;
    }
    for (const Message& message : messages) {
        if (peer.closing) {
            break; // 若某条消息导致连接关闭，后面的消息将不再处理
        }
        handleMessage(peer, message); // 逐条处理完整消息
    }
}

// DoIP消息总入口
void Gateway::handleMessage(Peer& peer, const Message& message) {
    const auto now = std::chrono::steady_clock::now();
    peer.lastActivity = now; // 更新活动时间
    switch (message.header.payloadType) { // 按照payload type分派
        case PayloadType::RoutingActivationRequest: // 路由激活请求
            handleRoutingActivation(peer, message);
            return;
        case PayloadType::AliveCheckResponse: // Alive Check的回应（2字节诊断仪逻辑地址）
            if (message.payload.size() == 2 && peer.routingActive &&
                uds::readU16(message.payload.data()) == peer.testerAddress) {
                peer.aliveCheckPending = false;
                peer.lastActivity = now;
            } else {
                ++stats_.protocolErrors; // 不会立刻关闭连接
            }
            return;
        case PayloadType::DiagnosticMessage:
            if (peer.routingActive) { 
                handleDiagnostic(peer, message);
            }
            return;
        default:
            // Before routing activation all unrelated payloads are silently
            // discarded. Afterwards an unknown type gets a generic NACK.
            if (peer.routingActive) {
                sendGenericNack(peer, GenericNackCode::UnknownPayloadType, true);
            }
            return;
    }
}

// 路由激活请求处理：谁能使用这条连接？
// 7字节：源地址2+激活类型1+保留4； 11字节在此基础上增加了厂商自定义字段 4字节
void Gateway::handleRoutingActivation(Peer& peer, const Message& message) {
    if (message.payload.size() != 7 && message.payload.size() != 11) {
        sendGenericNack(peer, GenericNackCode::InvalidPayloadLength, true);
        return;
    }
    const std::uint16_t tester = uds::readU16(message.payload.data()); // 源地址
    const uds::Byte activationType = message.payload[2]; // 激活类型
    LOG_INFO("Routing activation request fd=%d tester=0x%04X type=0x%02X allowed=%zu",
             peer.connection->fd(), tester, activationType, config_.testerAddresses.count(tester));
    uds::Byte responseCode = 0x10;
    if (config_.testerAddresses.count(tester) == 0) { // tester地址不在允许集合
        responseCode = 0x00; // unknown source address
    } else if (peer.routingActive && peer.testerAddress != tester) { // 当前socket已经激活为另一个诊断仪
        responseCode = 0x02; // this socket is registered to another SA
    } else if (activationType != 0x00) { // 激活类型非默认
        responseCode = 0x06; // unsupported activation type
    } else { // 同一个tester已经在其他socket激活
        for (const auto& item : peers_) { // 那么 遍历其他Peer
            if (item.second.get() != &peer && item.second->routingActive &&
                item.second->testerAddress == tester && !item.second->closing) {
                responseCode = 0x03; // 同一个tester已经在其他socket激活
                break;
            }
        }
    }

    // 构造路由激活响应
    uds::Bytes payload;
    uds::appendU16(payload, tester); // 诊断仪地址 2字节
    uds::appendU16(payload, config_.logicalAddress); // 网关逻辑地址 2字节
    payload.push_back(responseCode); // 响应类型 1字节
    payload.insert(payload.end(), 4, 0x00); // ISO reserved 4字节
    sendMessage(peer, encode(PayloadType::RoutingActivationResponse, payload)); // 构造DoIP报文
    if (responseCode == 0x10) { // 成功激活路由
        peer.routingActive = true;
        peer.testerAddress = tester;
        peer.aliveCheckPending = false;
        peer.lastActivity = std::chrono::steady_clock::now();
        LOG_INFO("Routing activated fd=%d tester=0x%04X", peer.connection->fd(), tester);
    } else { // 最终失败
        ++stats_.protocolErrors;
        closeAfterFlush(peer); // 尽量让响应先发出
    }
}

// 路由前的统一检查
void Gateway::handleDiagnostic(Peer& peer, const Message& message) {
    if (message.payload.size() < 5) { // 至少包含：源地址、目标地址各2字节；UDS至少1字节
        sendGenericNack(peer, GenericNackCode::InvalidPayloadLength, true);
        return;
    }
    const std::uint16_t source = uds::readU16(message.payload.data());
    const std::uint16_t target = uds::readU16(message.payload.data() + 2);
    const uds::Bytes request(message.payload.begin() + 4, message.payload.end());
    if (source != peer.testerAddress) { // source必须等于激活地址
        sendDiagnosticNack(peer, source, target, DiagnosticNackCode::InvalidSourceAddress,
                           request, true);
        return;
    }
    if (request.size() > config_.maxDiagnosticBytes) { // UDS长度检查
        sendDiagnosticNack(peer, source, target, DiagnosticNackCode::DiagnosticMessageTooLarge,
                           request);
        return;
    }
    if (target != config_.ethernetTarget && target != config_.canTarget) { // 目标地址检查
        sendDiagnosticNack(peer, source, target, DiagnosticNackCode::UnknownTargetAddress,
                           request);
        return;
    }
    if (peer.canBusy) { // 当前Peer忙
        sendDiagnosticNack(peer, source, target, DiagnosticNackCode::OutOfMemory, request);
        return;
    }

    if (target == config_.ethernetTarget) { // 目标ECU-A：本地同步处理
        sendMessage(peer, makeDiagnosticAck(PayloadType::DiagnosticPositiveAck, target, source,
                                            0x00, request)); // 先返回ACK
        ++stats_.localRequests;
        const uds::Bytes response = peer.server.handleRequest(request); // 处理请求UDS（M2: UDSserver）
        if (!response.empty()) {
            sendMessage(peer, encodeDiagnostic(target, source, response)); // 返回UDS响应
        }
        return;
    }

    // 目标ECU-B：建立CAN在途路由
    if (!canWorker_.ready()) { // CanWorker未准备好
        sendDiagnosticNack(peer, source, target, DiagnosticNackCode::TargetUnreachable, request);
        return;
    }
    if (canPending_) { // 全局CAN通道已经有事务
        sendDiagnosticNack(peer, source, target, DiagnosticNackCode::OutOfMemory, request);
        return;
    }

    // CAN路由状态之建立
    // 填写CanPending
    CanPending pending;
    pending.testerFd = peer.connection->fd();
    pending.testerAddress = source;
    pending.targetAddress = target;
    pending.requestService = request[0];
    pending.responseExpected = expectsResponse(request);
    canPending_ = std::move(pending);
    peer.canBusy = true;
    armCanTimeout(config_.canExtendedResponseTimeout); // 启动扩展超时，等待TX成功完成后，再切换至普通响应等待时间
    if (!canWorker_.send(request)) { // 投递给CanWorker，但是失败了
        clearCanPending(); // 清理在途路由等
        sendDiagnosticNack(peer, source, target, DiagnosticNackCode::TargetUnreachable, request); // 返回NACK
        return;
    }
    ++stats_.canRequests; 
    sendMessage(peer, makeDiagnosticAck(PayloadType::DiagnosticPositiveAck, target, source,
                                        0x00, request));
}

// 每100ms做什么？
void Gateway::handleHousekeeping() {
    const auto now = std::chrono::steady_clock::now();
    for (auto& item : peers_) {
        Peer& peer = *item.second;
        peer.server.onTick(now); // 令M2的时间状态持续推进
        if (!peer.routingActive || peer.closing) {
            continue; // 遍历下一个Peer
        }
        if (peer.aliveCheckPending) { // 等待AC回复
            if (now >= peer.aliveDeadline) { // 超过截止时间，关闭
                LOG_WARN("Alive Check timeout fd=%d; closing tester connection",
                         peer.connection->fd());
                ++stats_.protocolErrors;
                closeAfterFlush(peer);
            }
        } else if (now - peer.lastActivity >= config_.inactivityTimeout) { // 尚未发出，且不活动时间达到5秒
            sendMessage(peer, encode(PayloadType::AliveCheckRequest)); // 发送AC请求
            peer.aliveCheckPending = true;
            peer.aliveDeadline = now + config_.aliveResponseTimeout;
        }
    }
}

// 用于正常响应
void Gateway::sendMessage(Peer& peer, const uds::Bytes& message) {
    if (!peer.closing && peer.connection->connected()) {
        peer.connection->send(message.data(), message.size());
    }
}

// Payload type = 0x0000（DoIP通用格式错误）
void Gateway::sendGenericNack(Peer& peer, GenericNackCode code, bool close) {
    const uds::Bytes message = encode(PayloadType::GenericNack,
                                      uds::Bytes{static_cast<uds::Byte>(code)});
    if (peer.connection->connected()) {
        // NACK
        peer.connection->send(message.data(), message.size());
    }
    if (close) {
        closeAfterFlush(peer);
    }
}

// 构造0x8003，地址方向与原诊断请求相反
void Gateway::sendDiagnosticNack(Peer& peer, std::uint16_t source, std::uint16_t target,
                                 DiagnosticNackCode code, const uds::Bytes& request, bool close) {
    const uds::Bytes message = makeDiagnosticAck(PayloadType::DiagnosticNegativeAck, target, source,
                                                 static_cast<uds::Byte>(code), request);
    if (peer.connection->connected()) {
        peer.connection->send(message.data(), message.size());
    }
    if (close) {
        closeAfterFlush(peer);
    }
}

// 刷新后关闭
void Gateway::closeAfterFlush(Peer& peer) {
    if (peer.closing) {
        return; // 防止重复执行
    }
    peer.closing = true;
    if (canPending_ && canPending_->testerFd == peer.connection->fd()) { // 若该Peer持有CAN路由
        clearCanPending(); // 清除之
    }
    peer.connection->shutdown();
}

// 是否等待UDS响应？
bool Gateway::expectsResponse(const uds::Bytes& request) {
    if (request.size() < 2) {
        return true;
    }
    const bool suppress = (request[1] & uds::kSuppressPositiveResponseBit) != 0;
    return !(suppress && (request[0] == static_cast<uds::Byte>(uds::ServiceId::DiagnosticSessionControl) ||
                          request[0] == static_cast<uds::Byte>(uds::ServiceId::SecurityAccess) ||
                          request[0] == static_cast<uds::Byte>(uds::ServiceId::TesterPresent)));
}

// 启动或重置CAN超时
void Gateway::armCanTimeout(std::chrono::milliseconds timeout) {
    if (!canPending_) {
        return;
    }
    if (canPending_->timeoutTimer != 0) {
        loop_.cancelTimer(canPending_->timeoutTimer); // 取消旧定时器
    }
    canPending_->timeoutTimer = loop_.runAfter(timeout, [this] { // 创建新定时器
        if (!canPending_) {
            return;
        }
        canPending_->timeoutTimer = 0; // 再次把旧的取消
        ++stats_.canTimeouts; // 超时了
        LOG_WARN("CAN diagnostic route timeout fd=%d target=0x%04X; route reset",
                 canPending_->testerFd, canPending_->targetAddress); // 记录testerFd和target
        clearCanPending(); // 清理CAN路由
    });
}

// 清理CAN路由
void Gateway::clearCanPending() {
    if (!canPending_) {
        return;
    }
    const int fd = canPending_->testerFd;
    if (canPending_->timeoutTimer != 0) {
        loop_.cancelTimer(canPending_->timeoutTimer); // 取消旧定时器
    }
    canPending_.reset(); // 清理在途路由
    const auto peer = peers_.find(fd);
    if (peer != peers_.end()) {
        peer->second->canBusy = false; // 可以继续提交
    }
}

// CAN响应如何回到原tester
void Gateway::onCanResponse(const uds::Bytes& payload) {
    // 忽略非当前的响应
    if (!started_ || !canPending_ || !canPending_->responseExpected || payload.empty()) {
        LOG_WARN("Ignoring unsolicited or late CAN diagnostic payload (%zu bytes)", payload.size());
        return;
    }
    // 找到原始的Peer
    const auto it = peers_.find(canPending_->testerFd);
    if (it == peers_.end() || it->second->closing) { // 没找到或者正在关闭
        clearCanPending();
        return;
    }
    Peer& peer = *it->second;
    sendMessage(peer, encodeDiagnostic(canPending_->targetAddress,
                                       canPending_->testerAddress, payload)); // 封装成诊断信息并发送
    ++stats_.canResponses;
    const bool responsePending = uds::isNegativeResponse(payload) && payload.size() >= 3 &&
                                 payload[1] == canPending_->requestService &&
                                 uds::responseNrc(payload) == uds::Nrc::ResponsePending; // 判断是否为NRC 0x78
    if (responsePending) {
        armCanTimeout(config_.canExtendedResponseTimeout); // 启动扩展定时器
    } else {
        clearCanPending();
    }
}

// 发送完成后如何调整状态
void Gateway::onCanTxComplete(bool success, const std::string& message) {
    if (!canPending_) { // 没有在途路由
        return;
    }
    if (!success) { // CAN发送失败
        LOG_WARN("CAN request transmission failed fd=%d: %s", canPending_->testerFd,
                 message.c_str());
        clearCanPending();
        return;
    }
    if (!canPending_->responseExpected) { // 不需要UDS响应
        clearCanPending();
        return;
    }
    // 需要响应：将定时器从初始的扩展等待切换为普通等待
    armCanTimeout(config_.canResponseTimeout);
}

//  用于CanWorker上报的RX错误；CAN LinkError
void Gateway::onCanError(const std::string& message) {
    LOG_WARN("CAN worker error: %s", message.c_str()); // 记录日志
    if (canPending_) { // 清理当前CAN路由
        clearCanPending();
    }
}

} // namespace doip
