#pragma once

#include "diagnet/event_loop.hpp"
#include "isotp/codec.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace isotp {

struct Config {
    std::size_t maxPayload{kMaxPayloadSize}; // 最大UDS
    uds::Byte rxBlockSize{8}; // 本节点作为接收方：告知发送方的BS
    uds::Byte rxStmin{0x01}; // 本节点作为接收方：告知发送方的STmin
    std::chrono::milliseconds flowControlTimeout{1000}; // N_Bs，用于TX方向，等待时长
    std::chrono::milliseconds consecutiveFrameTimeout{1000}; // N_Cr，用于RX方向，等待时长
    std::uint32_t maxWaitFrames{5}; //防止对端永远发送wait，让TX一直处于等待状态
};

enum class Error {
    None,
    Busy,
    InvalidPayload,
    PayloadTooLarge,
    FlowControlTimeout,
    FlowControlOverflow,
    WaitFrameLimit,
    ConsecutiveFrameTimeout,
    SequenceError,
    ProtocolError,
    LinkError,
};

enum class Direction { Tx, Rx }; // 发送方向，接收方向

class Transport {
public:
    using FrameCallback = std::function<void(const CanFrame&)>; // 每当transport得到一张需要发送的CAN帧时调用
    using ReceiveCallback = std::function<void(const uds::Bytes&)>;// 接收方得到一条完整的UDS服务时调用
    using TxCompleteCallback = std::function<void(Error)>; // 表示本次UDS payload的发送状态机已经结束
    using ErrorCallback = std::function<void(Direction, Error, const std::string&)>; // 用于报告TX/RX错误，并携带可读错误信息

    Transport(diagnet::EventLoop& loop, Config config, FrameCallback frameCallback);

    bool send(const uds::Bytes& payload);
    void onFrame(const CanFrame& frame);
    void onLinkError(const std::string& message);
    void abort();

    bool txBusy() const { return txState_ != TxState::Idle; }
    bool rxBusy() const { return rxState_ != RxState::Idle; }

    void setReceiveCallback(ReceiveCallback callback) { receiveCallback_ = std::move(callback); }
    void setTxCompleteCallback(TxCompleteCallback callback) { txCompleteCallback_ = std::move(callback); }
    void setErrorCallback(ErrorCallback callback) { errorCallback_ = std::move(callback); }

private:
    // TX状态：没有正在发送的UDS；正在等待FC；当前可用生成并发送CF；等待指定的帧间隔
    enum class TxState { Idle, WaitFlowControl, Sending, WaitSeparation };
    // RX状态：没有正在重组的多帧消息；正在等待CF
    enum class RxState { Idle, Receiving };

    void handleFlowControl(const DecodedFrame& decoded);
    void startReception(const CanFrame& frame, const DecodedFrame& decoded);
    void handleConsecutiveFrame(const CanFrame& frame, const DecodedFrame& decoded);
    void sendBlock();
    void sendFlowControl(FlowStatus status);
    void armFlowControlTimer();
    void armConsecutiveFrameTimer();
    void finishTx(Error error);
    void finishRx(Error error, const std::string& message = {});
    void cancelTxTimers();
    void cancelRxTimer();

    diagnet::EventLoop& loop_;
    Config config_;
    FrameCallback frameCallback_;
    ReceiveCallback receiveCallback_;
    TxCompleteCallback txCompleteCallback_;
    ErrorCallback errorCallback_;

    TxState txState_{TxState::Idle};
    uds::Bytes txPayload_;
    std::size_t txOffset_{0}; // 下一个尚未发送的字节位置
    uds::Byte txSequence_{1}; // 下一张CF应该使用的序号
    uds::Byte txBlockSize_{0}; // 本节点作为发送方，对端告知的其BS
    std::size_t txFramesInBlock_{0}; // 当前块已经发送了多少CF
    std::chrono::milliseconds txSeparation_{0};
    std::uint32_t txWaitFrames_{0}; // 连续收到了多少张WAIT
    diagnet::TimerId fcTimer_{0}; // 等待FC的N_Bs定时器
    diagnet::TimerId separationTimer_{0}; // 等待CF的最小间隔定时器

    RxState rxState_{RxState::Idle};
    uds::Bytes rxPayload_; // 已重组的UDS数据
    std::size_t rxExpectedSize_{0}; // FF声明的完整UDS总长度
    uds::Byte rxSequence_{1}; // 下一张应该收到的CF序号
    std::size_t rxFramesInBlock_{0}; // 当前块已接收多少CF
    diagnet::TimerId cfTimer_{0}; // 等待下一张CF的N_Cr定时器
};

const char* errorName(Error error);

} // namespace isotp
