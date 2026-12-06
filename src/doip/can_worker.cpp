#include "doip/can_worker.hpp"

#include <future>
#include <utility>

// 给Endpoint创建一个独立的CAN EventLoop线程，并负责网络线程与CAN线程之间的任务投递、结果回传和安全停止

namespace doip {

CanWorker::~CanWorker() {
    stop();
}

// 启动线程并同步等待打开结果：参数：结果最终回到哪个EventLoop；CAN与ISO-TP配置；三个回调
bool CanWorker::start(diagnet::EventLoop& networkLoop, const CanConfig& config,
                      ReceiveCallback receiveCallback, TxCallback txCallback,
                      ErrorCallback errorCallback) {
    if (running_.load()) {
        return false;
    }

    networkLoop_ = &networkLoop;
    txCallback_ = std::move(txCallback);
    errorCallback_ = std::move(errorCallback);
    running_.store(true);

    // promise：一次性、单向的值传递通道
    // 一个线程把值放进去，另一个线程通过配对的std::future<T>用get()取出来
    std::promise<bool> opened; // CAN线程启动结果
    auto result = opened.get_future();

    // 创建CAN线程
    thread_ = std::thread([this, &networkLoop, config // 在线程内构造Endpoint
            ,receiveCallback = std::move(receiveCallback), &opened]() mutable {

        diagnet::EventLoop loop; // CAN的EventLoop
        canLoop_ = &loop;
        isotp::Endpoint endpoint(loop, config.requestId, config.responseId, config.transport);
        endpoint_ = &endpoint;
        
        // 接收回调：将完整的UDS投回网络线程
        endpoint.setReceiveCallback([&networkLoop, receiveCallback](const uds::Bytes& payload) mutable {
            networkLoop.runInLoop([receiveCallback, payload]() mutable { receiveCallback(payload); });
        });

        // TX完成回调：成功和失败分别回传
        // Endpoint回调在CAN线程被触发；网关回调在网络线程被执行
        endpoint.setTxCompleteCallback([this](isotp::Error error) {
            if (error == isotp::Error::None) { // 成功
                auto callback = txCallback_;
                networkLoop_->runInLoop([callback]() mutable { callback(true, {}); });
            } else {
                auto callback = txCallback_;
                const std::string message = isotp::errorName(error);
                networkLoop_->runInLoop([callback, message]() mutable { callback(false, message); });
            }
        });

        // 错误回调
        endpoint.setErrorCallback([this](isotp::Direction direction, isotp::Error error,
                                        const std::string& message) {
            // RX错误或链路错误
            // RX错误不属于本端发送结果
            if (direction == isotp::Direction::Rx || error == isotp::Error::LinkError) {
                postError(message);
            }
        });
        if (!endpoint.open(config.interface)) { // Endpoint打开失败
            ready_.store(false); // 通知start()失败
            opened.set_value(false); 
            endpoint_ = nullptr;
            canLoop_ = nullptr; // 不进入loop.loop()，CAN线程直接结束
            return;
        }
        ready_.store(true);
        opened.set_value(true); // 通知网络线程启动成功
        loop.loop(); // CAN线程进入长期事件循环
        endpoint.close();
        ready_.store(false);
        endpoint_ = nullptr;
        canLoop_ = nullptr;
    });
    const bool ok = result.get();
    if (!ok) {
        running_.store(false);
        thread_.join();
        networkLoop_ = nullptr;
        return false;
    }
    return true;
}

// 网络线程如何请求CAN线程发送
bool CanWorker::send(const uds::Bytes& payload) {
    // worker没启动；正在停止；Endpoint尚未成功打开；CAN EventLoop指针不可用
    if (!running_.load() || !ready_.load() || canLoop_ == nullptr) {
        return false; // 不可投递
    }

    // 准予投递，CAN线程执行
    canLoop_->runInLoop([this, payload] {
        // 任务入队时合法不代表出队执行时仍合法：异步之双重检查
        if (endpoint_ != nullptr && running_.load() && ready_.load()) {
            if (!endpoint_->send(payload)) { // Endpoint拒绝发送
                auto callback = txCallback_;
                networkLoop_->runInLoop([callback] { callback(false, "ISO-TP endpoint is busy or payload is invalid"); });
            }
        }
    });
    return true; // 发送任务已经成功投递到CAN的EventLoop
}

// 统一的错误跨线程回传
void CanWorker::postError(const std::string& message) {
    if (networkLoop_ == nullptr) { // 网络loop是否可用？
        return;
    }
    auto callback = errorCallback_;
    networkLoop_->runInLoop([callback, message] { // 网络线程执行
        if (callback) callback(message);
    });
}

// 正确停止
//需要解决四个问题：阻止新发送；在CAN线程关闭Endpoint；退出CAN EventLoop；等CAN线程完全结束
void CanWorker::stop() {
    // exchange(false)返回旧值并重设为false
    if (!running_.exchange(false)) { // 旧值为false，说明没有正常运行或已经停止
        if (thread_.joinable()) thread_.join(); // 将线程停止即可
        return;
    }

    // 旧值为true，本次调用是负责正式停止
    if (canLoop_ != nullptr) { // 投递在CAN线程上
        canLoop_->runInLoop([this] {
            if (endpoint_ != nullptr) endpoint_->close(); // 关闭
            if (canLoop_ != nullptr) canLoop_->quit(); // 退出
        });
    }
    if (thread_.joinable()) { // 等待CAN线程退出
        thread_.join();
    }
    // 清除控制状态
    ready_.store(false);
    canLoop_ = nullptr;
    endpoint_ = nullptr;
    networkLoop_ = nullptr;
}

} // namespace doip
