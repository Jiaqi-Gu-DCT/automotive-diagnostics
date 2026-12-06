#include "isotp/socket_can.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <linux/can.h>
#include <linux/can/raw.h>
#include <net/if.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

// 将项目的CanFrame转为Linux can_frame并发送；把Linux收到的can_frame转回项目的CanFrame，同时
// 用非阻塞I/O+epoll+输出队列来保证EventLoop不会被阻塞
// Transport是ISO-TP协议；本文件是Linux CAN适配层

namespace isotp {

SocketCanChannel::SocketCanChannel(diagnet::EventLoop& loop) : loop_(loop) {}

SocketCanChannel::~SocketCanChannel() {
    close();
}

// 建立并注册CAN_RAW（socket CAN的原始CAN帧协议）通道
// 使用interface，重点接收CAN ID为rxID的标准数据帧
bool SocketCanChannel::open(const std::string& interface, std::uint32_t rxId) {
    // 清理旧状态
    close();
    lastError_.clear();

    if (rxId > CAN_SFF_MASK) { // 限制为11位标准ID
        lastError_ = "only classic 11-bit CAN identifiers are supported";
        return false;
    }
    // 将接口名转换为内核接口编号
    const unsigned int index = ::if_nametoindex(interface.c_str());
    if (index == 0) { // 接口不存在
        lastError_ = "unknown CAN interface " + interface + ": " + std::strerror(errno);
        return false;
    }

    // 创建非阻塞的CAN_RAW socket
    // PF_CAN:创建CAN协议族socket；SOCK_RAW：原始帧接口；CAN_RAW：使用SocketCAN的原始CAN帧协议
    socket_.reset(::socket(PF_CAN, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, CAN_RAW));
    if (!socket_.valid()) { // 创建失败
        lastError_ = std::string("CAN_RAW socket: ") + std::strerror(errno);
        return false;
    }

    // CAN ID（希望匹配的值）, CAN MASK（哪些位需要参与匹配）
    const can_filter filter{static_cast<canid_t>(rxId),
                            static_cast<canid_t>(CAN_SFF_MASK | CAN_EFF_FLAG | CAN_RTR_FLAG)};

    // 告诉内核这个CAN RAW socket只接收哪些CAN ID的帧，不匹配的帧在内核层就被丢弃，不进用户态
    if (::setsockopt(socket_.fd(), SOL_CAN_RAW, CAN_RAW_FILTER, &filter, sizeof(filter)) != 0) {
        lastError_ = std::string("CAN_RAW_FILTER: ") + std::strerror(errno);
        close();
        return false;
    }
    // 绑定至接口
    sockaddr_can address{}; // CAN socket地址里没有IP和端口，主要是用地址族AF_CAN和CAN接口索引
    address.can_family = AF_CAN;
    address.can_ifindex = static_cast<int>(index);
    if (::bind(socket_.fd(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        lastError_ = std::string("bind ") + interface + ": " + std::strerror(errno);
        close();
        return false;
    }

    // 将CAN fd注册入EventLoop
    if (!loop_.addFd(socket_.fd(), EPOLLIN, [this](std::uint32_t events) { handleEvent(events); })) {
        lastError_ = "cannot register CAN fd with EventLoop";
        close();
        return false;
    }
    eventsRegistered_ = true;
    return true;
}

// 先移除事件，再关闭fd
void SocketCanChannel::close() {
    if (eventsRegistered_) {
        loop_.removeFd(socket_.fd()); // 1.从EventLoop中删除fd
        eventsRegistered_ = false; // 2.标记为未注册
    }
    socket_.reset(); // 关闭fd
    output_.clear(); // 清空输出队列
}

// 发送一张CAN帧
bool SocketCanChannel::send(const CanFrame& frame) {
    // socket有效，11位CAN ID，DLC = 1~8(数据区有效长度)
    if (!socket_.valid() || frame.id > CAN_SFF_MASK || frame.dlc == 0 || frame.dlc > 8) {
        return false;
    }
    if (!output_.empty()) { // 等待队列有帧
        if (output_.size() >= 2048) {
            lastError_ = "CAN transmit queue is full";
            return false;
        }
        // 继续排队，不能绕过旧帧发新帧
        output_.push_back(frame);
        return true; // 情况1：帧加入了等待队列
    }

    // 转换成Linux can_frame
    can_frame raw{};
    raw.can_id = frame.id;
    raw.can_dlc = frame.dlc;
    std::copy(frame.data.begin(), frame.data.begin() + frame.dlc, raw.data);

    // 将can_frame尝试写入socket
    const ssize_t written = ::write(socket_.fd(), &raw, sizeof(raw));
    if (written == static_cast<ssize_t>(sizeof(raw))) {
        return true; // 情况2：完整地写入了
    }
    if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) { // 暂时不可写
        output_.push_back(frame); // 放入等待队列
        updateEvents();
        return true; // 情况1
    }
    if (written < 0 && errno == EINTR) { // 被信号中断
        output_.push_back(frame);
        updateEvents();
        return true;
    }

    // 其他错误或短写（小于sizeof(raw)）
    // CAN是一张具有原子意义的帧，不接受短写
    fail(written < 0 ? std::string("CAN write: ") + std::strerror(errno)
                     : "short CAN frame write");
    return false;
}

// epoll事件统一分派
void SocketCanChannel::handleEvent(std::uint32_t events) {
    if ((events & EPOLLERR) != 0) { // 优先处理错误
        fail("CAN socket reported EPOLLERR");
        return;
    }
    if ((events & EPOLLIN) != 0) { // 处理可读事件
        handleRead();
    }
    if (socket_.valid() && (events & EPOLLOUT) != 0) { // 处理可写事件
        handleWrite();
    }
}

// 处理可读事件
void SocketCanChannel::handleRead() {
    while (socket_.valid()) {
        can_frame raw{};
        const ssize_t count = ::read(socket_.fd(), &raw, sizeof(raw));
        if (count == static_cast<ssize_t>(sizeof(raw))) {
            // 恰好完整读取且：不是29位扩展帧、RTR远程帧、CAN错误帧；且DLC不超过8字节、已设置接收回调
            if ((raw.can_id & (CAN_EFF_FLAG | CAN_RTR_FLAG | CAN_ERR_FLAG)) == 0 &&
                raw.can_dlc <= 8 && receiveCallback_) {
                CanFrame frame;
                frame.id = raw.can_id & CAN_SFF_MASK; // 只保留11位标准ID
                frame.dlc = raw.can_dlc;
                std::copy_n(raw.data, raw.can_dlc, frame.data.begin());
                receiveCallback_(frame);
            }
            continue; // 继续读取下一张
        }
        if (count < 0 && errno == EINTR) { // 信号中断，重新读取
            continue;
        }
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) { // 正常结束读取
            return;
        }
        // 其他错误或帧长度异常（不做半帧读取）
        fail(count < 0 ? std::string("CAN read: ") + std::strerror(errno)
                       : "invalid CAN frame size");
        return;
    }
}

// 处理可写事件
void SocketCanChannel::handleWrite() {
    while (socket_.valid() && !output_.empty()) { // socket有效且输出队列有内容
        const CanFrame& frame = output_.front(); // 取出最早入队帧
        can_frame raw{}; // 准备复制
        raw.can_id = frame.id;
        raw.can_dlc = frame.dlc;
        std::copy(frame.data.begin(), frame.data.begin() + frame.dlc, raw.data); // 复制
        const ssize_t written = ::write(socket_.fd(), &raw, sizeof(raw));
        if (written == static_cast<ssize_t>(sizeof(raw))) { // 刚好完整写入
            output_.pop_front(); // 删除这个帧
            continue; // 继续写
        }
        if (written < 0 && errno == EINTR) { // 队首不动，立即充实
            continue;
        }
        if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) { // 保留队列，下次再写
            break;
        }
        // 其他错误或短写
        fail(written < 0 ? std::string("CAN write: ") + std::strerror(errno)
                         : "short CAN frame write");
        return;
    }
    // 更新epoll关注事件
    if (socket_.valid()) {
        updateEvents();
    }
}

// 更新事件
void SocketCanChannel::updateEvents() {
    if (eventsRegistered_) {
        // 有数据积压才监听写，队列为空立刻停止监听
        loop_.updateFd(socket_.fd(), EPOLLIN | (output_.empty() ? 0U : static_cast<std::uint32_t>(EPOLLOUT)));
    }
}

// 统一错误关闭与通知
void SocketCanChannel::fail(const std::string& message) {
    // 保存错误
    lastError_ = message;
    auto callback = errorCallback_;
    close();
    if (callback) {
        callback(message);
    }
}

} // namespace isotp
