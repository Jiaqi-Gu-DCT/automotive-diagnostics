#include "uds/frame_codec.hpp"

// 从TCP字节流中取出完整的UDS请求
// 线上格式：4字节大端长度 N + N字节的UDS请求数据

namespace uds {

// 输入：M1的接收Buffer；输出：本次拆出的所有完整UDS帧 
FrameError DirectTcpFrameDecoder::push(diagnet::Buffer& input, std::vector<Bytes>& frames) {
    // 长度头是否完整？
    while (input.readableBytes() >= 4) {
        const std::uint32_t length = readU32(reinterpret_cast<const Byte*>(input.peek()));
        if (length == 0) { // 空的UDS请求
            input.retrieveAll();
            return FrameError::EmptyPayload;
        }
        if (length > kMaxUdsPayload) { // 超出字节限制
            input.retrieveAll();
            return FrameError::OversizedPayload;
        }
        if (input.readableBytes() < 4 + length) { // 还没到齐完整的帧
            // 保留在Buffer，等待下一次recv()
            return FrameError::None; 
        }

        // 移除长度头
        input.retrieve(4);
        frames.emplace_back(reinterpret_cast<const Byte*>(input.peek()),
                            reinterpret_cast<const Byte*>(input.peek()) + length);
        // 移除UDS请求数据
        input.retrieve(length);

        //while继续执行，当一次TCP接收中可能包含多个UDS请求时，拆出所有完整的UDS请求
    }
    return FrameError::None;
}

// 作用与push相反
// 输入UDS payload，前面添加长度头，返回可以发送的完整TCP数据块
Bytes encodeDirectTcpFrame(const Bytes& payload) {
    if (payload.empty() || payload.size() > kMaxUdsPayload) { // 非法长度检查
        return {};
    }
    Bytes frame;
    // 预留出长度头的容量
    frame.reserve(payload.size() + 4);
    appendU32(frame, static_cast<std::uint32_t>(payload.size()));
    frame.insert(frame.end(), payload.begin(), payload.end());
    return frame;
}

} // namespace uds
