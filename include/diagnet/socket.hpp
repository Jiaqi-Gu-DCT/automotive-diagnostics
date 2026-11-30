#pragma once

#include <cstdint>
#include <netinet/in.h>
#include <string>

namespace diagnet {

// 文件描述符的 RAII 封装：禁止复制、允许移动，析构时自动关闭 fd。
class Socket {
public:
    Socket() = default;
    explicit Socket(int fd) : fd_(fd) {}
    ~Socket();

    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    Socket(Socket&& other) noexcept;
    Socket& operator=(Socket&& other) noexcept;

    int fd() const { return fd_; }
    bool valid() const { return fd_ >= 0; }
    int release();
    void reset(int fd = -1);

    static Socket createTcp();
    static Socket createUdp();

private:
    int fd_{-1};
};

bool setReuseAddress(int fd, bool enabled);
bool setReusePort(int fd, bool enabled);
bool bindIpv4(int fd, const std::string& ip, std::uint16_t port);
bool listenSocket(int fd, int backlog = 128);
std::uint16_t localPort(int fd);
std::string ipv4ToString(const sockaddr_in& address);
std::uint16_t networkPort(const sockaddr_in& address);
sockaddr_in makeIpv4Address(const std::string& ip, std::uint16_t port);

} // namespace diagnet
