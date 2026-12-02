#pragma once

#include "diagnet/buffer.hpp"
#include "uds/types.hpp"

namespace uds {

enum class FrameError { None, EmptyPayload, OversizedPayload };

class DirectTcpFrameDecoder {
public:
    FrameError push(diagnet::Buffer& input, std::vector<Bytes>& frames);
};

Bytes encodeDirectTcpFrame(const Bytes& payload);

} // namespace uds
