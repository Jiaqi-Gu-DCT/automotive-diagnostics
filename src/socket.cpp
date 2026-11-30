#include "diagnet/socket.hpp"

#include "diagnet/logger.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <sys/socket.h>
#include <unistd.h>

namespace diagnet {

Socket::~Socket() { reset(); }

Socket::Socket(Socket&& other) noexcept : fd_(other.release()) {}

Socket& Socket::operator=(Socket&& other) noexcept {
    if (this != &other) {
        reset(other.release());
    }
    return *this;
}

int Socket::release() {
    const int result = fd_;
    fd_ = -1;
    return result;
}

void Socket::reset(int fd) {
    if (fd_ >= 0) {
        ::close(fd_);
    }
    fd_ = fd;
}

Socket Socket::createTcp() {
    return Socket(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
}

Socket Socket::createUdp() {
    return Socket(::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
}

bool setReuseAddress(int fd, bool enabled) {
    const int value = enabled ? 1 : 0;
    return ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &value, sizeof(value)) == 0;
}

bool setReusePort(int fd, bool enabled) {
    const int value = enabled ? 1 : 0;
    return ::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &value, sizeof(value)) == 0;
}

sockaddr_in makeIpv4Address(const std::string& ip, std::uint16_t port) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    if (::inet_pton(AF_INET, ip.c_str(), &address.sin_addr) != 1) {
        LOG_ERROR("Invalid IPv4 address: %s", ip.c_str());
        address.sin_addr.s_addr = htonl(INADDR_NONE);
    }
    return address;
}

bool bindIpv4(int fd, const std::string& ip, std::uint16_t port) {
    const sockaddr_in address = makeIpv4Address(ip, port);
    return ::bind(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0;
}

bool listenSocket(int fd, int backlog) {
    return ::listen(fd, backlog) == 0;
}

std::uint16_t localPort(int fd) {
    sockaddr_in address{};
    socklen_t length = sizeof(address);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) != 0) {
        return 0;
    }
    return ntohs(address.sin_port);
}

std::string ipv4ToString(const sockaddr_in& address) {
    char text[INET_ADDRSTRLEN]{};
    if (::inet_ntop(AF_INET, &address.sin_addr, text, sizeof(text)) == nullptr) {
        return {};
    }
    return text;
}

std::uint16_t networkPort(const sockaddr_in& address) {
    return ntohs(address.sin_port);
}

} // namespace diagnet
