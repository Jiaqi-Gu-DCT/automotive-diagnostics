#include "isotp/endpoint.hpp"

// socket_can负责“怎么读写CAN帧”，transport负责“怎么把UDS拆成/组成CAN帧”
// endpoint负责将二者拼接，并规定从哪个CAN ID发、从哪个CAN ID收。保证上层不需要直接操作CAN socket，输入与输出都是UDS完整的数据 

namespace isotp {

Endpoint::Endpoint(diagnet::EventLoop& loop, std::uint32_t txId, std::uint32_t rxId,
                   Config config)
    // 保存loop、txId、rxId；构造channel_；构造transport_
    : loop_(loop), txId_(txId), rxId_(rxId), channel_(loop),
      transport_(loop, config, [this](const CanFrame& frame) {
          CanFrame addressed = frame;
          addressed.id = txId_;
          if (!channel_.send(addressed)) { // 发送被拒绝
              loop_.runAfter(std::chrono::milliseconds(0), [this] {
                // 这里是先登记一个错误处理的任务
                // 将错误处理推迟至当前协议操作结束后，避免在transport内部同步重入transport
                  transport_.onLinkError(channel_.lastError().empty()
                                             ? "CAN transmit queue rejected a frame"
                                             : channel_.lastError());
              });
          }
      }) {
    channel_.setReceiveCallback([this](const CanFrame& frame) { transport_.onFrame(frame); }); // 接收回调
    channel_.setErrorCallback([this](const std::string& message) { transport_.onLinkError(message); }); // 错误回调
}

bool Endpoint::open(const std::string& interface) { // 只打开底层（channel）通道
    return channel_.open(interface, rxId_);
}

void Endpoint::close() {
    // 先终止ISO-TP状态机，再关闭CAN socket
    transport_.abort(); // 协议状态清理
    channel_.close(); // 底层I/O清理
}

bool Endpoint::send(const uds::Bytes& payload) {
    // CAN通道已准备好，并且Transport接受了这次发送
    return channel_.ready() && transport_.send(payload); 
}

} // namespace isotp
