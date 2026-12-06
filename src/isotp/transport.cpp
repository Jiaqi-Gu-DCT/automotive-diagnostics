#include "isotp/transport.hpp"

#include <algorithm>
#include <utility>

// 将完整的UDS服务拆分为一组CAN帧发送；或将一组CAN帧重组成完整的UDS服务
// 处理流控、序号、分块、发送间隔、超时和异常清理，负责ISO-TP运输
// 真正的CAN ID由Endpoint填充

namespace isotp {

Transport::Transport(diagnet::EventLoop& loop, Config config, FrameCallback frameCallback)
    : loop_(loop), config_(config), frameCallback_(std::move(frameCallback)) {
    std::chrono::milliseconds validated;
    if (!stminToDelay(config_.rxStmin, validated)) {
        config_.rxStmin = 0x00;
    }
    config_.maxPayload = std::min(config_.maxPayload, kMaxPayloadSize);
}

// 一次UDS发送如何开始
bool Transport::send(const uds::Bytes& payload) {
    // 拒绝情况：上一个TX还未结束；payload为空；超过了本地发送上限
    if (txState_ != TxState::Idle || payload.empty() || payload.size() > config_.maxPayload) {
        return false;
    }
    txPayload_ = payload;
    txOffset_ = 0;
    txSequence_ = 1;
    txFramesInBlock_ = 0;
    txWaitFrames_ = 0;

    // 单帧SF发送即可
    if (payload.size() <= 7) {
        txState_ = TxState::Sending;
        frameCallback_(makeSingleFrame(0, txPayload_)); // 生成SF并交给帧回调
        finishTx(Error::None);
        return true;
    }

    // 大的payload：发送FF后等待FC
    txOffset_ = 6; // 后移6字节（前面两个字节保存：FF标记和长度）
    txState_ = TxState::WaitFlowControl;
    armFlowControlTimer();
    frameCallback_(makeFirstFrame(0, txPayload_));
    return true;
}

// 所有接收CAN帧的统一入口
void Transport::onFrame(const CanFrame& frame) {
    const auto decoded = decode(frame); // 解析一张CAN帧
    if (!decoded) {
        // 帧格式错误，且有活跃的TX/RX，则终止对应状态机并清理
        if (txState_ != TxState::Idle) {
            finishTx(Error::ProtocolError);
        }
        if (rxState_ != RxState::Idle) {
            finishRx(Error::ProtocolError, "invalid ISO-TP PCI");
        }
        // 只忽略这张非法帧即可
        return;
    }
    switch (decoded->type) {
        case PciType::SingleFrame: { // 单帧SF
            if (rxState_ != RxState::Idle) { // 当前正在重组另一个多帧消息
                // 被打断了，放弃旧重组并报告协议错误，然后继续处理这张新的SF
                finishRx(Error::ProtocolError, "single frame interrupted segmented reception");
            }
            // 取出完整的UDS
            uds::Bytes payload(frame.data.begin() + static_cast<std::ptrdiff_t>(decoded->dataOffset),
                               frame.data.begin() + static_cast<std::ptrdiff_t>(decoded->dataOffset + decoded->dataSize));
            // SF不需要进入receiving，也不需要等待FC
            if (receiveCallback_) {
                receiveCallback_(payload);
            }
            return;
        }
        case PciType::FirstFrame: // 首帧FF
            startReception(frame, *decoded); // 开展一段多帧的接收
            return;
        case PciType::ConsecutiveFrame: // 连续帧CF
            handleConsecutiveFrame(frame, *decoded);  
            return;
        case PciType::FlowControl: // 流控帧FC
            if (txState_ == TxState::WaitFlowControl) {
                // FC只在TX在等待流控时处理，否则直接忽略
                handleFlowControl(*decoded);
            }
            return;
        default:
            return;
    }
}

// TX如何响应流控帧FC
void Transport::handleFlowControl(const DecodedFrame& decoded) {
    if (decoded.flowStatus == FlowStatus::Overflow) {
        // 接收方无法接收了，立即失败，放弃整个TX
        finishTx(Error::FlowControlOverflow);
        return;
    }
    if (decoded.flowStatus == FlowStatus::Wait) {
        // 继续等，但要限制次数和时间
        if (++txWaitFrames_ > config_.maxWaitFrames) {
            finishTx(Error::WaitFrameLimit);
            return;
        }
        armFlowControlTimer();
        return;
    }

    // CTS状态：接收对端发送参数
    std::chrono::milliseconds separation;
    if (!stminToDelay(decoded.stmin, separation)) {
        // 转换stmin为毫秒发生错误
        finishTx(Error::ProtocolError);
        return;
    }
    txWaitFrames_ = 0;
    txBlockSize_ = decoded.blockSize;
    txFramesInBlock_ = 0;
    txSeparation_ = separation; // stmin（ms）
    if (fcTimer_ != 0) {
        loop_.cancelTimer(fcTimer_);
        fcTimer_ = 0;
    }
    txState_ = TxState::Sending;
    sendBlock(); // 开始发送CF
}

// 收到FF后如何建立RX状态
void Transport::startReception(const CanFrame& frame, const DecodedFrame& decoded) {
    if (rxState_ != RxState::Idle) { // 旧的重组还没完成：旧的还没处理完就来了新的FF
        finishRx(Error::ProtocolError, "first frame interrupted segmented reception");
        // 放弃旧数据，报告错误并开始准备接收新的FF
    }
    if (decoded.payloadLength > config_.maxPayload) { // 检查本地的接收能力
        sendFlowControl(FlowStatus::Overflow); // 告知无法接收
        if (errorCallback_) {
            errorCallback_(Direction::Rx, Error::PayloadTooLarge, "ISO-TP receive buffer overflow");
        }
        return;
    }
    rxExpectedSize_ = decoded.payloadLength; // payload总长度
    rxPayload_.clear(); // 清理旧数据
    rxPayload_.reserve(rxExpectedSize_); // 扩容
    // 保存FF中的首6字节
    rxPayload_.insert(rxPayload_.end(),
                      frame.data.begin() + static_cast<std::ptrdiff_t>(decoded.dataOffset),
                      frame.data.begin() + static_cast<std::ptrdiff_t>(decoded.dataOffset + decoded.dataSize));
    
    // 初始化接收状态
    rxSequence_ = 1;
    rxFramesInBlock_ = 0;
    rxState_ = RxState::Receiving;

    // 启动N_Cr，并回复CTS
    armConsecutiveFrameTimer();
    sendFlowControl(FlowStatus::ContinueToSend);
}

// 逐张重组CF
void Transport::handleConsecutiveFrame(const CanFrame& frame, const DecodedFrame& decoded) {
    if (rxState_ != RxState::Receiving) {
        // 没有接收上下文就忽略
        return;
    }
    if (decoded.sequenceNumber != rxSequence_) { // 序号检查
        finishRx(Error::SequenceError, "ISO-TP consecutive-frame sequence mismatch");
        return;
    }
    const std::size_t remaining = rxExpectedSize_ - rxPayload_.size(); // 还缺多少数据
    const std::size_t copySize = std::min(remaining, decoded.dataSize); // 裁剪末尾填充（真正有效的字节数）
    rxPayload_.insert(rxPayload_.end(),
                      frame.data.begin() + static_cast<std::ptrdiff_t>(decoded.dataOffset),
                      frame.data.begin() + static_cast<std::ptrdiff_t>(decoded.dataOffset + copySize));
    rxSequence_ = static_cast<uds::Byte>((rxSequence_ + 1) & 0x0F);
    ++rxFramesInBlock_;

    if (rxPayload_.size() == rxExpectedSize_) {// 达到总长度
        finishRx(Error::None);
        return;
    }
    if (copySize == 0) { // 防止空推进
        // 防止：消息还没收完整，但这一帧没有推进任何数据
        finishRx(Error::ProtocolError, "empty consecutive frame before completion");
        return;
    }
    armConsecutiveFrameTimer(); // 刷新Nrc
    if (config_.rxBlockSize != 0 && rxFramesInBlock_ >= config_.rxBlockSize) {
        // 达到本地BS，发送下一张CTS
        rxFramesInBlock_ = 0;
        sendFlowControl(FlowStatus::ContinueToSend);
    }
}

// CF发送的核心循环
// 函数同时处理：每次最多取7字节；CF序号；总数据是否发完；BS块结束；STmin间隔逻辑
void Transport::sendBlock() {
    // 只要处于发送中状态
    while (txState_ == TxState::Sending) {
        // 最多取7字节
        const std::size_t size = std::min<std::size_t>(7, txPayload_.size() - txOffset_);
        // 生成CF
        CanFrame frame = makeConsecutiveFrame(0, txSequence_, txPayload_.data() + txOffset_, size);

        // 更新进度
        txOffset_ += size;
        txSequence_ = static_cast<uds::Byte>((txSequence_ + 1) & 0x0F);
        ++txFramesInBlock_;

        // 输出CAN帧
        frameCallback_(frame);

        if (txOffset_ == txPayload_.size()) { // 全部发完，立即结束
            finishTx(Error::None);
            return;
        }
        if (txBlockSize_ != 0 && txFramesInBlock_ >= txBlockSize_) { // 达到BS，等待下一张FC
            txState_ = TxState::WaitFlowControl;
            armFlowControlTimer();
            return;
        }
        if (txSeparation_.count() > 0) { // STmin>0，启动间隔定时器
            txState_ = TxState::WaitSeparation;
            separationTimer_ = loop_.runAfter(txSeparation_, [this] {
                separationTimer_ = 0; // 启动了就清除旧的定时器
                if (txState_ == TxState::WaitSeparation) {
                    txState_ = TxState::Sending;
                    sendBlock(); // 发送下一张
                }
            });
            return;
        }
        // 如果STmin=0，则无需创建定时器，继续while
    }
}

// 发送本地的接收策略
void Transport::sendFlowControl(FlowStatus status) {
    frameCallback_(makeFlowControl(0, status, config_.rxBlockSize, config_.rxStmin));
}

// 定时器：等待FC：N_Bs
// 在：发送FF后；收到WAIT后；一个BS块发送完成后启动或重启
void Transport::armFlowControlTimer() { 
    if (fcTimer_ != 0) {
        loop_.cancelTimer(fcTimer_); // 清除旧值
    }
    // 一次性定时器
    fcTimer_ = loop_.runAfter(config_.flowControlTimeout, [this] {
        fcTimer_ = 0; // 启动了，就将旧的定时器清除之
        if (txState_ == TxState::WaitFlowControl) { // 超时
            finishTx(Error::FlowControlTimeout);
        }
    });
}

// 定时器：等待CF：N_Cr
// 在：收到FF后；每收到一张合法CF后完成启动或重启
void Transport::armConsecutiveFrameTimer() {
    if (cfTimer_ != 0) {
        loop_.cancelTimer(cfTimer_);
    }
    cfTimer_ = loop_.runAfter(config_.consecutiveFrameTimeout, [this] {
        cfTimer_ = 0;
        if (rxState_ == RxState::Receiving) { // 超时
            finishRx(Error::ConsecutiveFrameTimeout);
        }
    });
}

// 统一结束发送并清理（无论成功还是失败）
void Transport::finishTx(Error error) {
    cancelTxTimers(); // 取消所有定时器

    // 复位TX上下文
    txState_ = TxState::Idle;
    txPayload_.clear();
    txOffset_ = 0;

    // 是失败的 报告错误
    if (error != Error::None && errorCallback_) {
        errorCallback_(Direction::Tx, error, errorName(error));
    }
    // 无论成功还是失败都报告TX完成
    if (txCompleteCallback_) {
        txCompleteCallback_(error);
    }
}

// 统一结束接收并清理
void Transport::finishRx(Error error, const std::string& message) {
    cancelRxTimer();
    rxState_ = RxState::Idle;
    uds::Bytes completed;
    // 成功时，取走全部数据
    if (error == Error::None) {
        completed = std::move(rxPayload_);
    }
    // 复位状态
    rxPayload_.clear();
    rxExpectedSize_ = 0;
    rxFramesInBlock_ = 0;
    if (error != Error::None) {
        if (errorCallback_) {
            errorCallback_(Direction::Rx, error, message.empty() ? errorName(error) : message);
        }
        return;
    }
    if (receiveCallback_) {
        receiveCallback_(completed);
    }
}

// 取消发送方向的定时器
void Transport::cancelTxTimers() {
    if (fcTimer_ != 0) {
        loop_.cancelTimer(fcTimer_);
        fcTimer_ = 0;
    }
    if (separationTimer_ != 0) {
        loop_.cancelTimer(separationTimer_);
        separationTimer_ = 0;
    }
}

// 取消接收方向的定时器
void Transport::cancelRxTimer() {
    if (cfTimer_ != 0) {
        loop_.cancelTimer(cfTimer_);
        cfTimer_ = 0;
    }
}

// 底层CAN链路失败
void Transport::onLinkError(const std::string& message) {
    // 当前是否有活跃的操作（两个方向）？
    const bool busy = txState_ != TxState::Idle || rxState_ != RxState::Idle;
    if (txState_ != TxState::Idle) {
        finishTx(Error::LinkError); //处理TX
    }
    if (rxState_ != RxState::Idle) {
        finishRx(Error::LinkError, message); // 处理RX
    }
    if (!busy && errorCallback_) { // 链路空闲时出错，也要上报
        errorCallback_(Direction::Tx, Error::LinkError, message);
    }
}

// 静默地强制复位：只负责清理ISO-TP状态，不负责关闭CAN socket
void Transport::abort() {
    // 取消TX/RX定时器
    cancelTxTimers();
    cancelRxTimer();
    // TX/RX状态全改为Idle
    txState_ = TxState::Idle;
    rxState_ = RxState::Idle;
    // 清空payload
    txPayload_.clear();
    rxPayload_.clear();
    // 清除偏移和预期长度
    txOffset_ = 0;
    rxExpectedSize_ = 0;
}

// 错误码转成日志文本
const char* errorName(Error error) {
    switch (error) {
        case Error::None: return "none";
        case Error::Busy: return "busy";
        case Error::InvalidPayload: return "invalid payload";
        case Error::PayloadTooLarge: return "payload too large";
        case Error::FlowControlTimeout: return "flow-control timeout (N_Bs)";
        case Error::FlowControlOverflow: return "receiver overflow";
        case Error::WaitFrameLimit: return "too many wait frames";
        case Error::ConsecutiveFrameTimeout: return "consecutive-frame timeout (N_Cr)";
        case Error::SequenceError: return "sequence-number mismatch";
        case Error::ProtocolError: return "protocol error";
        case Error::LinkError: return "CAN link error";
        default: return "unknown";
    }
}

} // namespace isotp
