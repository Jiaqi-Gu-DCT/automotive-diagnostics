#include "uds/tcp_client.hpp"

#include "diagnet/logger.hpp"

// 诊断仪请求的调度与响应管理
// 发请求、收响应、顺序、超时与异常清理

namespace uds {

UdsTcpClient::UdsTcpClient(diagnet::EventLoop& loop) : loop_(loop), transport_(loop) {
    transport_.setConnectionCallback([this](const diagnet::TcpConnectionPtr& connection) {
        onConnection(connection);
    });
    transport_.setMessageCallback([this](const diagnet::TcpConnectionPtr& connection, diagnet::Buffer* input) {
        onMessage(connection, input);
    });
    transport_.setErrorCallback([this](const std::string& error) { onTransportError(error); });
}

UdsTcpClient::~UdsTcpClient() {
    // 取消active_的超时定时器，防止析构后timer回调访问悬空this
    if (active_ && active_->timeoutTimer != 0) {
        loop_.cancelTimer(active_->timeoutTimer);
    }
}

void UdsTcpClient::connect(const std::string& ip, std::uint16_t port) {
    if (connected_ || connecting_) { // 若已连接/连接中，则忽略
        return;
    }
    connecting_ = true;
    connectNotified_ = false; // 第一次连接，当然还没通知
    transport_.connect(ip, port);
    // 连接结果通过connectCallback_异步通知
}

// 主动断开，并令所有在途/排队请求失败
void UdsTcpClient::disconnect() {
    connected_ = false;
    connecting_ = false;
    transport_.disconnect();
    failAll(ClientError::Disconnected, "client disconnected");
}

// 返回还未完成的请求数 ，即：排队中+等待中
std::size_t UdsTcpClient::pendingRequests() const {
    return queue_.size() + (active_ ? 1 : 0);
}

// 线程安全地提交一个UDS请求，入队后触发发送
void UdsTcpClient::request(Bytes request, ResponseCallback callback) {
    // 所有逻辑均在loop线程中执行，故而queue_和active_不需要锁
    loop_.runInLoop([this, request = std::move(request), callback = std::move(callback)]() mutable {
        if (request.empty() || request.size() > kMaxUdsPayload) { // 无请求或请求数超限
            callback(ClientResult{{}, ClientError::InvalidRequest, "empty or oversized UDS request"});
            return;
        }
        if (!connected_ && !connecting_) { // 既不是已连接，也没有正在连接，发了和没发都是一样的
            callback(ClientResult{{}, ClientError::Disconnected, "connect the tester before sending requests"});
            return;
        }
        if (pendingRequests() >= 64) { // 防止无限堆积挤占内存
            callback(ClientResult{{}, ClientError::QueueFull, "UDS request queue is full"});
            return;
        }
        queue_.push_back(Pending{std::move(request), std::move(callback), 0});
        sendNext();
    });
}

// 判断是否回复正响应
bool UdsTcpClient::expectsResponse(const Bytes& request) {
    if (request.size() < 2) { // 无法判断子功能，则保守地认为需要正响应
        return true;
    }
    const Byte service = request[0];
    const bool hasSuppressBit = (request[1] & kSuppressPositiveResponseBit) != 0;

    // 有抑制位 且 服务是0x10/0x27/0x3E，则不等待正响应；否则等
    return !(hasSuppressBit && (service == static_cast<Byte>(ServiceId::DiagnosticSessionControl) ||
                                service == static_cast<Byte>(ServiceId::SecurityAccess) ||
                                service == static_cast<Byte>(ServiceId::TesterPresent)));
}

// 发送下一个排队的请求
void UdsTcpClient::sendNext() {
    if (active_ || !connected_) { // 已经有正在等待响应的请求了，或者不处于已连接状态
        return;
    }
    if (queue_.empty()) { // 等待发送队列为空
        if (idleCallback_) { // 通知当前没有请求了
            idleCallback_();
        }
        return;
    }

    // 无正等待响应之请求&&等待发送队列也有请求
    // 取队首发送，等待响应
    active_.emplace(std::move(queue_.front()));
    queue_.pop_front();

    // 编码（形成TCP数据块）并发送
    const Bytes frame = encodeDirectTcpFrame(active_->request);
    transport_.connection()->send(frame.data(), frame.size());
    if (!expectsResponse(active_->request)) { // 若不等待正响应
        completeActive(ClientResult{Bytes{}, ClientError::None, "positive response suppressed"});
        return;
    }
    armTimeout(p2_);
}

// 为当前active_请求设置/重置超时定时器
void UdsTcpClient::armTimeout(std::chrono::milliseconds timeout) {
    if (!active_) {
        return;
    }
    if (active_->timeoutTimer != 0) { // 取消原始的timer
        loop_.cancelTimer(active_->timeoutTimer);
    }

    active_->timeoutTimer = loop_.runAfter(timeout, [this] {
        if (active_) { // 超时后，active_还在，则处理之
            completeActive(ClientResult{{}, ClientError::Timeout, "UDS response timeout"});
        }
    });
}

// 处理连接事件
void UdsTcpClient::onConnection(const diagnet::TcpConnectionPtr& connection) {
    if (connection->connected()) {
        connected_ = true;
        connecting_ = false;
        if (!connectNotified_) { // 还没通知
            connectNotified_ = true;
            if (connectCallback_) {
                connectCallback_(true, {});
            }
        }
        sendNext();
        return;
    }

    // 关闭连接过程中
    const bool wasConnecting = connecting_; // 断开前是否在连接中
    connected_ = false;
    connecting_ = false;
    if (wasConnecting && !connectNotified_) { // 连接中且没通知过，才回调连接失败
        // 连接成功后正常的断线不会回调
        connectNotified_ = true;
        if (connectCallback_) {
            connectCallback_(false, "TCP connection closed during connect");
        }
    }
    // 使所有在途/排队的请求均失败
    failAll(ClientError::Disconnected, "TCP connection closed");
}

// 传输层错误的统一入口（connect拒绝、socket错误等）
void UdsTcpClient::onTransportError(const std::string& error) {
    // 只可能在连接过程/连接中发生
    connecting_ = false;
    connected_ = false;
    if (!connectNotified_) {
        connectNotified_ = true;
        if (connectCallback_) {
            connectCallback_(false, error);
        }
    }
    failAll(ClientError::Disconnected, error);
}

// 数据可读回调：拆帧，帧错误断连，正常帧逐条onFrame
void UdsTcpClient::onMessage(const diagnet::TcpConnectionPtr&, diagnet::Buffer* input) {
    std::vector<Bytes> frames;
    const FrameError error = decoder_.push(*input, frames); // frames存入已拆分的UDS完整帧，返回FrameError类型
    if (error != FrameError::None) { // 帧出错了：EmptyPayload/OversizePayload
        failAll(ClientError::ProtocolError, "invalid direct-TCP frame"); // 使所有在途/排队的请求均失败
        transport_.disconnect(); // 断开连接
        connected_ = false;
        return;
    }

    for (const Bytes& frame : frames) {
        onFrame(frame); // 对每个正常的帧实施处理
    }
}

// 处理一个响应帧：校验、处理0x78 ResponsePending、动态更新P2/P2*、完成请求
void UdsTcpClient::onFrame(const Bytes& response) {
    if (!active_) { // 当前没有等待响应的请求
        // 忽略非请求的UDS响应
        LOG_WARN("Ignoring unsolicited UDS response: %s", hexString(response).c_str());
        return;
    }

    const Byte requestService = active_->request[0]; // 请求的SID（ServiceId）

    // 负响应（0x7F），且回显的SID与当前请求的SID相匹配，且Nrc == 0x78
    if (isNegativeResponse(response) && response[1] == requestService &&
        responseNrc(response) == Nrc::ResponsePending) {
        // 将超时从P2转为P2*
        armTimeout(p2Star_);
        // 0x78必须拦截，不能使之运行completeActive，应该继续等待最终的响应
        return;
    }

    // 是否是匹配的正响应
    const bool validPositive = !response.empty() && response[0] == static_cast<Byte>(requestService + 0x40);
    // 是否是匹配的负响应
    const bool validNegative = isNegativeResponse(response) && response[1] == requestService;

    // 收到了一个不匹配的响应，这说明协议层出现问题（对端乱发、帧错位、SID解析错误），但流没坏，不断开连接
    if (!validPositive && !validNegative) {
        completeActive(ClientResult{response, ClientError::ProtocolError, "response SID does not match request"});
        return;
    }

    // 正响应，且是切换会话0x10（UDS标准规定，只有0x10的正响应会携带P2/P2*字段）
    // 且字节数大小符合要求(SID 子服务 P2[2字节] P2*[2字节])
    if (validPositive && requestService == static_cast<Byte>(ServiceId::DiagnosticSessionControl) &&
        response.size() >= 6) {
        p2_ = std::chrono::milliseconds(readU16(response.data() + 2));
        p2Star_ = std::chrono::milliseconds(readU16(response.data() + 4) * 10); // P2*单位是10ms
    }

    // 最终响应，完成请求
    completeActive(ClientResult{response, ClientError::None, {}});
}

// 完成当前的active_请求(收到响应后，把这个请求收尾)
void UdsTcpClient::completeActive(ClientResult result) {
    if (!active_) {
        return;
    }
    Pending completed = std::move(active_.value()); // 取走
    active_.reset();
    if (completed.timeoutTimer != 0) { // 取消timer
        loop_.cancelTimer(completed.timeoutTimer);
    }
    if (completed.callback) { // 回调
        completed.callback(result);
    }
    sendNext(); // 调度下一个
}

// 断线与传输错误
void UdsTcpClient::failAll(ClientError error, const std::string& message) {
    std::vector<Pending> failed;
    if (active_) { // 值的数量<=1，故不需要while循环
        failed.push_back(std::move(active_.value())); // 移入failed
        active_.reset(); // 清空（optional要么没有，要么只有一个值，且不属于容器，没有clear()）
    }
    while (!queue_.empty()) { // 可能有很多
        failed.push_back(std::move(queue_.front())); // 移入failed
        queue_.pop_front(); // 清空
    }
    for (auto& pending : failed) { // 遍历failed
        if (pending.timeoutTimer != 0) { // 取消timer
            loop_.cancelTimer(pending.timeoutTimer);
        }
        if (pending.callback) { // 回调错误
            pending.callback(ClientResult{{}, error, message});
        }
    }
    if (!failed.empty() && idleCallback_) { // 只有falied非空即 请求失败时才调用idleCallback_
        idleCallback_();
    }
}

} // namespace uds
