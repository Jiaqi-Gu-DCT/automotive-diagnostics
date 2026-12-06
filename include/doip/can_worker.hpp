#pragma once

#include "diagnet/event_loop.hpp"
#include "isotp/endpoint.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>

// CAN协议栈的线程管理者和跨线程网关：发送走network→CAN，
// 接收、发送结果和错误走CAN→network，停止时先禁止新任务，再在CAN线程关闭协议栈，最后join

namespace doip {

// CAN子系统的启动参数
struct CanConfig {
    std::string interface{"vcan0"}; // SocketCAN接口名，在真实的硬件环境中可能是"can0"
    std::uint32_t requestId{0x7E0}; // 网关向ECU-B发送诊断请求的CAN ID，作为Endpoint的txid
    std::uint32_t responseId{0x7E8}; // 网关接收ECU-B响应的CAN ID，作为Endpoint的rxid
    isotp::Config transport; // 保存ISO-TP参数
};

// Owns the CAN EventLoop thread. TCP and CAN never share mutable protocol
// state: all cross-thread hand-off goes through M1 EventLoop::runInLoop().
class CanWorker {
public:
    using ReceiveCallback = std::function<void(const uds::Bytes&)>; // CAN侧已经重组出一条完整的UDS
    using TxCallback = std::function<void(bool, const std::string&)>; // 报告一次ISO-TP发送的结果
    using ErrorCallback = std::function<void(const std::string&)>; // 报告需要网关感知的接收错误或链路错误

    CanWorker() = default;
    ~CanWorker();

    bool start(diagnet::EventLoop& networkLoop, const CanConfig& config,
               ReceiveCallback receiveCallback, TxCallback txCallback,
               ErrorCallback errorCallback);
    bool send(const uds::Bytes& payload);
    void stop();
    bool ready() const { return ready_.load(); }

private:
    void postError(const std::string& message);

    std::thread thread_; // CanWorker拥有并管理CAN工作线程
    diagnet::EventLoop* canLoop_{nullptr}; // 非拥有的指向CAN线程中创建的EventLoop
    isotp::Endpoint* endpoint_{nullptr}; // 指向CAN线程栈上的对象
    diagnet::EventLoop* networkLoop_{nullptr}; // 指向外部的网络EventLoop，由start()传入
    std::atomic<bool> running_{false}; // CanWorker是否处于已启动、允许工作的生命周期
    std::atomic<bool> ready_{false}; // CAN线程中的Endpoint是否已经成功open()
    TxCallback txCallback_;
    ErrorCallback errorCallback_;
};

} // namespace doip
