#include "doip/client.hpp"

#include "diagnet/logger.hpp"

#include <utility>

// M4诊断仪侧的DoIP客户端状态机
// TCP建立连接--DoIP路由激活--UDS请求排队--等待诊断ACK--等待UDS响应--处理P2/P2*和NRC 0X78--回调诊断仪CLI

namespace doip {

Client::Client(diagnet::EventLoop& loop, std::uint16_t testerAddress)
    : loop_(loop), testerAddress_(testerAddress), transport_(loop) {
    transport_.setConnectionCallback([this](const diagnet::TcpConnectionPtr& connection) {
        onConnection(connection);
    });
    transport_.setMessageCallback([this](const diagnet::TcpConnectionPtr& connection,
                                        diagnet::Buffer* input) {
        onMessage(connection, input);
    });
    transport_.setErrorCallback([this](const std::string& error) { onTransportError(error); });
}

Client::~Client() {
    if (routingTimer_ != 0) loop_.cancelTimer(routingTimer_); // 取消路由激活定时器
    // 取消当前active请求的超时定时器，避免定时器稍后访问已经销毁的Client
    if (active_ && active_->timeoutTimer != 0) loop_.cancelTimer(active_->timeoutTimer);
}

// 启动TCP建连
void Client::connect(const std::string& ip, std::uint16_t port) {
    if (tcpConnected_ || connecting_) return;
    connecting_ = true;
    connectNotified_ = false; // 还未通知
    transport_.connect(ip, port);
}

// 断开连接
void Client::disconnect() {
    tcpConnected_ = false;
    routingActive_ = false;
    connecting_ = false;
    if (routingTimer_ != 0) {
        loop_.cancelTimer(routingTimer_);
        routingTimer_ = 0;
    }
    transport_.disconnect(); // TCP断连
    failAll(ClientError::Disconnected, "client disconnected");
}

// 提交一个UDS请求
void Client::request(std::uint16_t target, uds::Bytes request, ResponseCallback callback) {
    // 保证后续所有状态之修改都在Client所属的EventLoop中执行
    loop_.runInLoop([this, target, request = std::move(request),
                     callback = std::move(callback)]() mutable {
        if (request.empty() || request.size() > uds::kMaxUdsPayload) {
            callback(ClientResult{{}, ClientError::InvalidRequest, "empty or oversized UDS request"});
            return;
        }
        if (!tcpConnected_ && !connecting_) {
            callback(ClientResult{{}, ClientError::Disconnected, "connect and activate routing first"});
            return;
        }
        if (pendingRequests() >= 64) { // 队列上限
            callback(ClientResult{{}, ClientError::QueueFull, "DoIP request queue is full"});
            return;
        }
        // 入队
        queue_.push_back(Pending{target, std::move(request), std::move(callback), 0, false});
        sendNext();
    });
}

// TCP连接成功后：先进行DoIP路由激活
// 路由激活请求：0x0005
void Client::onConnection(const diagnet::TcpConnectionPtr& connection) {
    if (connection->connected()) { // 已连接
        // 构造路由激活请求
        tcpConnected_ = true;
        uds::Bytes payload; // 共计7字节
        uds::appendU16(payload, testerAddress_); // 诊断仪逻辑地址 2字节
        payload.push_back(0x00); // default routing activation 激活类型 1字节
        payload.insert(payload.end(), 4, 0x00); // 四个字节的0
        // 编码为DoIP请求
        const uds::Bytes request = encode(PayloadType::RoutingActivationRequest, payload); // 路由激活请求：0x0005
        connection->send(request.data(), request.size()); // 通过TCP发送至网关

        // 启动2秒的路由激活定时器
        routingTimer_ = loop_.runAfter(std::chrono::milliseconds(2000), [this] {
            routingTimer_ = 0; // 清除旧定时器
            if (!routingActive_) { // 超时处理
                if (!connectNotified_) {
                    connectNotified_ = true;
                    if (connectCallback_) connectCallback_(false, "routing activation timeout");
                }
                connecting_ = false;
                failAll(ClientError::Timeout, "routing activation timeout");
                transport_.disconnect(); // 断开TCP
            }
        });
        return;
    }

    // 不是已连接的状态
    const bool wasConnecting = connecting_;
    tcpConnected_ = false;
    routingActive_ = false;
    connecting_ = false;
    if (routingTimer_ != 0) {
        loop_.cancelTimer(routingTimer_);
        routingTimer_ = 0;
    }
    if (wasConnecting && !connectNotified_) {
        connectNotified_ = true;
        if (connectCallback_) connectCallback_(false, "TCP closed before routing activation");
    }
    failAll(ClientError::Disconnected, "TCP connection closed");
}
// TCP传输层错误的统一清理入口
void Client::onTransportError(const std::string& error) {
    tcpConnected_ = false;
    routingActive_ = false;
    connecting_ = false;
    if (routingTimer_ != 0) {
        loop_.cancelTimer(routingTimer_);
        routingTimer_ = 0;
    }
    if (!connectNotified_) {
        connectNotified_ = true;
        if (connectCallback_) connectCallback_(false, error);
    }
    failAll(ClientError::Disconnected, error);
}

void Client::onMessage(const diagnet::TcpConnectionPtr&, diagnet::Buffer* input) {
    std::vector<Message> messages;
    const DecodeError error = decoder_.push(*input, messages); // 取出TCP字节流中多条完整的DoIP报文
    if (error != DecodeError::None) { // 出错了
        failAll(ClientError::ProtocolError, "invalid DoIP generic header");
        transport_.disconnect();
        return;
    }
    for (const Message& message : messages) { // 对于每一条完整的DoIP报文都予以处理
        handleMessage(message);
    }
}

void Client::handleMessage(const Message& message) {
    switch (message.header.payloadType) { // 按照DoIP报文的类型来分派
        case PayloadType::RoutingActivationResponse: //0x0006，网关返回路由激活结果
            handleRoutingResponse(message); // 处理路由激活响应
            return;
        case PayloadType::AliveCheckRequest: { // 0x0007，网关检查设备是否仍在线
            // 要求：payload必须为空，且TCP已经连接，否则忽略
            if (!message.payload.empty() || !tcpConnected_) return;
            const uds::Bytes response = encode(PayloadType::AliveCheckResponse, [this] {
                uds::Bytes payload;
                uds::appendU16(payload, testerAddress_);
                return payload;
            }()); // response是诊断仪的地址
            if (transport_.connection()) { // 发送在线的8字节通用头+2字节诊断仪的地址组成的DoIP报文
                transport_.connection()->send(response.data(), response.size());
            }
            return;
        }
        // 网关接收或拒绝诊断报文 都调用handleAck()【0x8002/0x8003】
        case PayloadType::DiagnosticPositiveAck:
        case PayloadType::DiagnosticNegativeAck:
            handleAck(message);
            return;
        case PayloadType::DiagnosticMessage: // 0x8001，携带源地址、目标地址和UDS数据
            handleDiagnostic(message);
            return;
        case PayloadType::GenericNack: // 0x0000，DoIP通用头负确认
            failAll(ClientError::ProtocolError, "gateway returned a generic DoIP NACK");
            return;
        default: // 忽略
            return;
    }
}

// 处理路由激活响应
// 路由激活响应 0x0006
void Client::handleRoutingResponse(const Message& message) {
    // 路由已经激活成功了 或者payload无法取得必要字段：
    // Tester LA(2) + Entity LA(2) + ResponseCode(1) + Reserved(4) = 9
    if (routingActive_ || message.payload.size() < 9) return;
    if (routingTimer_ != 0) { // 已经收到响应，取消路由激活定时器
        loop_.cancelTimer(routingTimer_);
        routingTimer_ = 0;
    }
    const std::uint16_t tester = uds::readU16(message.payload.data()); // 前两个字节：诊断仪的逻辑地址
    const uds::Byte code = message.payload[4]; // 响应码（0x10表示路由激活成功）
    if (tester != testerAddress_ || code != 0x10) { // 激活失败
        connecting_ = false;
        if (!connectNotified_) {
            connectNotified_ = true;
            if (connectCallback_) {
                connectCallback_(false, "routing activation rejected, code=" +
                                            std::to_string(static_cast<unsigned>(code)));
            }
        }
        failAll(ClientError::RoutingActivationRejected, "routing activation rejected");
        transport_.disconnect(); // 断开TCP
        return;
    }

    // 激活成功
    routingActive_ = true;
    connecting_ = false;
    if (!connectNotified_) {
        connectNotified_ = true;
        if (connectCallback_) connectCallback_(true, {});
    }
    // 路由激活之前提交的UDS请求可以先进入queue_，待激活成功后由sendnext自动开始发送
    sendNext();
}

// 真正地发送下一条诊断消息
void Client::sendNext() {
    if (active_ || !routingActive_) return; // 无法发送：有请求正在执行或路由尚未激活
    if (queue_.empty()) { // 没有排队请求
        if (idleCallback_) idleCallback_(); // 即一批命令已经执行完毕
        return;
    }

    active_.emplace(std::move(queue_.front())); //取出队首之请求
    queue_.pop_front();
    // 构造DoIP诊断信息
    const uds::Bytes message = encodeDiagnostic(testerAddress_, active_->target, active_->request);
    transport_.connection()->send(message.data(), message.size()); // 将完整的DoIP报文通过TCP发送之
    armTimeout(ackTimeout_); // 默认先等500ms的诊断ACK
}

// 同一个请求如何切换超时阶段
void Client::armTimeout(std::chrono::milliseconds timeout) {
    if (!active_) return;
    if (active_->timeoutTimer != 0) loop_.cancelTimer(active_->timeoutTimer); // 取消旧的定时器
    // 新的定时器：发送诊断消息：等ACK，默认500ms；收到ACK：等UDS响应，P2；收到NRC 0X78：继续等待最终响应，P2*
    active_->timeoutTimer = loop_.runAfter(timeout, [this] {
        if (active_) {
            completeActive(ClientResult{{}, ClientError::Timeout,
                                        active_->acknowledged ? "UDS response timeout"
                                                              : "DoIP diagnostic ACK timeout"});
        }
    });
}

// ACK到底确认了何？收到0x8002或0x8003后进入
void Client::handleAck(const Message& message) {
    // 没有active请求，则ACK不属于当前调度过程
    // payload至少需要2字节源地址、2字节目标地址和1字节的ACK码
    if (!active_ || message.payload.size() < 5) return;
    const std::uint16_t source = uds::readU16(message.payload.data());
    const std::uint16_t target = uds::readU16(message.payload.data() + 2);
    if (source != active_->target || target != testerAddress_) { // 检查地址
        completeActive(ClientResult{{}, ClientError::ProtocolError, "DoIP ACK address mismatch"});
        return;
    }
    if (message.header.payloadType == PayloadType::DiagnosticNegativeAck) { // 0x8003
        // 网关没有接受诊断信息
        completeActive(ClientResult{{}, ClientError::DiagnosticNack,
                                    "DoIP diagnostic NACK code=" +
                                        std::to_string(static_cast<unsigned>(message.payload[4]))});
        return;
    }

    // 0x8002
    if (message.payload[4] != 0x00) { // 合法的ACK码必须是0x00
        completeActive(ClientResult{{}, ClientError::ProtocolError, "nonzero DoIP positive ACK code"});
        return;
    }
    active_->acknowledged = true; // 网关已接受这条诊断信息
    // 收到ACK后，client判断请求是否需要继续等待UDS响应
    if (!expectsResponse(active_->request)) {
        completeActive(ClientResult{uds::Bytes{}, ClientError::None, "positive response suppressed"});
        return;
    }
    // 需要等待正响应则进入P2阶段
    armTimeout(p2_ + transportMargin_);
}

// 处理真正的UDS响应 收到0x8001后进入
void Client::handleDiagnostic(const Message& message) {
    if (!active_) { // 非当前请求主动等待的响应
        LOG_WARN("Ignoring unsolicited DoIP diagnostic response");
        return;
    }
    std::uint16_t source = 0;
    std::uint16_t target = 0;
    uds::Bytes response;
    if (!decodeDiagnostic(message, source, target, response)) { // 解码消息失败
        completeActive(ClientResult{{}, ClientError::ProtocolError, "invalid DoIP diagnostic response"});
        return;
    }
    if (source != active_->target || target != testerAddress_) { // 检查地址
        completeActive(ClientResult{{}, ClientError::ProtocolError, "DoIP response address mismatch"});
        return;
    }
    const uds::Byte requestService = active_->request[0]; // SID(如 22 F1 90)

    // 是NRC三字节负响应且负响应回显的SID匹配（如 7F 22 78），且NRC是0x78
    if (uds::isNegativeResponse(response) && response.size() >= 3 &&
        response[1] == requestService && uds::responseNrc(response) == uds::Nrc::ResponsePending) {
        armTimeout(p2Star_ + transportMargin_); // 转为P2*并保留传输余量
        return;
    }
    const bool validPositive = !response.empty() &&
                               response[0] == static_cast<uds::Byte>(requestService + 0x40); // 有效的正响应
    const bool validNegative = uds::isNegativeResponse(response) && response.size() >= 3 &&
                               response[1] == requestService; // 有效的负响应
    if (!validPositive && !validNegative) { // 不该收到的内容
        completeActive(ClientResult{response, ClientError::ProtocolError,
                                    "response SID does not match request"});
        return;
    }
    if (validPositive && requestService == static_cast<uds::Byte>(uds::ServiceId::DiagnosticSessionControl) &&
        response.size() >= 6) { 
        // 正响应，且是切换会话0x10（UDS标准规定，只有0x10的正响应会携带P2/P2*字段）
        // 且字节数大小符合要求(SID 子服务 P2[2字节] P2*[2字节])
        p2_ = std::chrono::milliseconds(uds::readU16(response.data() + 2));
        p2Star_ = std::chrono::milliseconds(uds::readU16(response.data() + 4) * 10);
    }
    completeActive(ClientResult{response, ClientError::None, {}});
}

// 是否等待UDS响应
bool Client::expectsResponse(const uds::Bytes& request) {
    if (request.size() < 2) return true; // 单字节请求本就非法
    const bool suppress = (request[1] & uds::kSuppressPositiveResponseBit) != 0; // 取出抑制位
    return !(suppress && (request[0] == static_cast<uds::Byte>(uds::ServiceId::DiagnosticSessionControl) ||
                          request[0] == static_cast<uds::Byte>(uds::ServiceId::SecurityAccess) ||
                          request[0] == static_cast<uds::Byte>(uds::ServiceId::TesterPresent) ||
                          request[0] == static_cast<uds::Byte>(uds::ServiceId::ReadDTCInformation)));
}

// 正常结束当前请求
void Client::completeActive(ClientResult result) {
    if (!active_) return; // 防止重复完成
    Pending completed = std::move(active_.value()); // 先移出
    active_.reset(); // 旧请求结束
    if (completed.timeoutTimer != 0) loop_.cancelTimer(completed.timeoutTimer); // 取消定时器
    if (completed.callback) completed.callback(result); // 回调上层
    sendNext(); // 调度下一条
}

// 连接级失败时清空所有请求
// TCP断开、路由激活失败、DoIP格式错误、用户主动断开连接等情况
void Client::failAll(ClientError error, const std::string& message) {
    std::vector<Pending> failed;
    // 全部移入失败，逐个处理
    if (active_) {
        failed.push_back(std::move(active_.value()));
        active_.reset();
    }
    while (!queue_.empty()) {
        failed.push_back(std::move(queue_.front()));
        queue_.pop_front();
    }
    for (auto& pending : failed) {
        if (pending.timeoutTimer != 0) loop_.cancelTimer(pending.timeoutTimer); // 取消定时器
        if (pending.callback) pending.callback(ClientResult{{}, error, message}); // 上层通知
    }
    if (!failed.empty() && idleCallback_) idleCallback_();  // 通知进入空闲
}

const char* clientErrorName(ClientError error) {
    switch (error) {
        case ClientError::None: return "none";
        case ClientError::Timeout: return "timeout";
        case ClientError::Disconnected: return "disconnected";
        case ClientError::ProtocolError: return "protocol error";
        case ClientError::QueueFull: return "queue full";
        case ClientError::InvalidRequest: return "invalid request";
        case ClientError::RoutingActivationRejected: return "routing activation rejected";
        case ClientError::DiagnosticNack: return "diagnostic NACK";
        default: return "unknown";
    }
}

} // namespace doip
