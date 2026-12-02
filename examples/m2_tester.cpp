#include "diagnet/event_loop.hpp"
#include "diagnet/logger.hpp"
#include "uds/security.hpp"
#include "uds/tcp_client.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <sys/epoll.h>
#include <unistd.h>
#include <vector>

namespace {

std::string trim(std::string value) {
    const auto first = std::find_if_not(value.begin(), value.end(), [](unsigned char c) { return std::isspace(c); });
    const auto last = std::find_if_not(value.rbegin(), value.rend(), [](unsigned char c) { return std::isspace(c); }).base();
    if (first >= last) {
        return {};
    }
    return std::string(first, last);
}

bool parseUnsigned(const std::string& text, std::uint32_t& value, int base = 16) {
    if (text.empty()) {
        return false;
    }
    char* end = nullptr;
    errno = 0;
    const unsigned long parsed = std::strtoul(text.c_str(), &end, base);
    if (errno != 0 || end != text.c_str() + text.size()) {
        return false;
    }
    value = static_cast<std::uint32_t>(parsed);
    return true;
}

class TesterShell {
public:
    TesterShell(diagnet::EventLoop& loop, std::vector<std::string> script)
        : loop_(loop), client_(loop), interactive_(script.empty()), script_(std::move(script)) {
        client_.setConnectCallback([this](bool ok, const std::string& error) { onConnect(ok, error); });
        client_.setIdleCallback([this] { onIdle(); });
    }

    void run(const std::string& ip, std::uint16_t port) {
        if (interactive_) {
            int flags = ::fcntl(STDIN_FILENO, F_GETFL, 0);
            ::fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);
            stdinRegistered_ = loop_.addFd(STDIN_FILENO, EPOLLIN, [this](std::uint32_t events) {
                onStdin(events);
            });
            printHelp();
        }
        client_.connect(ip, port);
        loop_.loop();
    }

    int exitCode() const { return exitCode_; }

private:
    static void printHelp() {
        std::cout <<
            "Commands:\n"
            "  session default|extended|programming\n"
            "  unlock                         request seed and submit demo key\n"
            "  read F190 [F195 ...]           read DID(s), hex\n"
            "  write F190 <17-char-VIN>       write VIN (extended + unlocked)\n"
            "  write <DID> hex:<bytes>        write raw DID bytes\n"
            "  dtc count|list|supported [mask]\n"
            "  dtc clear [FFFFFF]             clear group/all (extended + unlocked)\n"
            "  tester present|quiet           TesterPresent, quiet suppresses response\n"
            "  keepalive <milliseconds>       periodic quiet TesterPresent\n"
            "  raw 22 F1 90                   raw UDS request, hex\n"
            "  help | quit\n";
    }

    void onStdin(std::uint32_t events) {
        if ((events & (EPOLLERR | EPOLLHUP)) != 0) {
            loop_.removeFd(STDIN_FILENO);
            stdinRegistered_ = false;
            return;
        }
        char buffer[1024];
        while (true) {
            const ssize_t count = ::read(STDIN_FILENO, buffer, sizeof(buffer));
            if (count > 0) {
                stdinBuffer_.append(buffer, static_cast<std::size_t>(count));
                std::size_t newline = 0;
                while ((newline = stdinBuffer_.find('\n')) != std::string::npos) {
                    std::string line = stdinBuffer_.substr(0, newline);
                    stdinBuffer_.erase(0, newline + 1);
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    execute(trim(line));
                }
            } else if (count == 0) {
                loop_.removeFd(STDIN_FILENO);
                stdinRegistered_ = false;
                return;
            } else if (errno == EINTR) {
                continue;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return;
            } else {
                std::cerr << "stdin read failed\n";
                loop_.removeFd(STDIN_FILENO);
                stdinRegistered_ = false;
                return;
            }
        }
    }

    void onConnect(bool ok, const std::string& error) {
        if (!ok) {
            std::cerr << "Connect failed: " << error << '\n';
            exitCode_ = 1;
            loop_.quit();
            return;
        }
        std::cout << "Connected to virtual ECU\n";
        if (!interactive_) {
            runNextScript();
        }
    }

    void onIdle() {
        if (!interactive_) {
            runNextScript();
        }
    }

    void runNextScript() {
        if (scriptIndex_ < script_.size()) {
            execute(script_[scriptIndex_++]);
        } else {
            loop_.quit();
        }
    }

    void scriptError(const std::string& message) {
        std::cerr << message << '\n';
        if (!interactive_) {
            exitCode_ = 2;
            loop_.quit();
        }
    }

    void send(uds::Bytes request) {
        sendWithCallback(request, [this, request](const uds::ClientResult& result) {
            printResult(request, result);
        });
    }

    void sendWithCallback(uds::Bytes request, uds::UdsTcpClient::ResponseCallback callback) {
        std::cout << "> " << uds::hexString(request) << '\n';
        client_.request(std::move(request), std::move(callback));
    }

    static void printResult(const uds::Bytes& request, const uds::ClientResult& result) {
        if (!result.transportOk()) {
            std::cerr << "Transport error " << static_cast<int>(result.error) << ": " << result.message << '\n';
            return;
        }
        if (result.response.empty()) {
            std::cout << "< no response (suppressed)\n";
            return;
        }
        std::cout << "< " << uds::hexString(result.response);
        if (uds::isNegativeResponse(result.response)) {
            std::cout << "  " << uds::nrcName(uds::responseNrc(result.response));
        }
        std::cout << '\n';
        if (!result.positive()) {
            return;
        }
        const uds::Bytes& response = result.response;
        if (response[0] == 0x50 && response.size() >= 6) {
            std::cout << "  session=0x" << std::hex << static_cast<unsigned>(response[1])
                      << std::dec << " P2=" << uds::readU16(response.data() + 2)
                      << "ms P2*=" << uds::readU16(response.data() + 4) * 10 << "ms\n";
        } else if (response[0] == 0x62 && request.size() == 3 && response.size() >= 3) {
            const uds::Bytes value(response.begin() + 3, response.end());
            const bool printable = std::all_of(value.begin(), value.end(), [](uds::Byte byte) {
                return byte >= 0x20 && byte <= 0x7E;
            });
            if (printable) {
                std::cout << "  DID 0x" << std::hex << uds::readU16(response.data() + 1) << std::dec
                          << " = " << std::string(value.begin(), value.end()) << '\n';
            }
        } else if (response[0] == 0x59 && response.size() >= 3) {
            if (response[1] == 0x01 && response.size() >= 6) {
                std::cout << "  matching DTC count = " << uds::readU16(response.data() + 4) << '\n';
            } else if ((response[1] == 0x02 || response[1] == 0x0A) && (response.size() - 3) % 4 == 0) {
                for (std::size_t offset = 3; offset + 4 <= response.size(); offset += 4) {
                    std::cout << "  DTC=0x" << std::hex << std::uppercase << std::setw(6) << std::setfill('0')
                              << uds::readU24(response.data() + offset)
                              << " status=0x" << std::setw(2) << static_cast<unsigned>(response[offset + 3])
                              << std::dec << '\n';
                }
            }
        }
    }

    void execute(const std::string& line) {
        std::istringstream input(line);
        std::string command;
        input >> command;
        if (command.empty()) {
            return;
        }
        if (command == "help") {
            printHelp();
            if (!interactive_) runNextScript();
            return;
        }
        if (command == "quit") {
            loop_.quit();
            return;
        }
        if (command == "session") {
            std::string name;
            input >> name;
            uds::Byte subFunction = 0;
            if (name == "default") subFunction = 0x01;
            if (name == "programming") subFunction = 0x02;
            if (name == "extended") subFunction = 0x03;
            if (subFunction == 0) {
                scriptError("Usage: session default|extended|programming");
                return;
            }
            send({0x10, subFunction});
            return;
        }
        if (command == "unlock") {
            sendWithCallback({0x27, 0x01}, [this](const uds::ClientResult& result) {
                printResult({0x27, 0x01}, result);
                if (!result.positive() || result.response.size() != 6) {
                    return;
                }
                const std::uint32_t seed = uds::readU32(result.response.data() + 2);
                std::cout << "  seed=0x" << std::hex << seed << std::dec << '\n';
                if (seed == 0) {
                    std::cout << "  security level already unlocked\n";
                    return;
                }
                uds::Bytes keyRequest{0x27, 0x02};
                uds::appendU32(keyRequest, uds::SecurityAccess::computeKey(seed));
                send(keyRequest);
            });
            return;
        }
        if (command == "read") {
            uds::Bytes request{0x22};
            std::string didText;
            while (input >> didText) {
                std::uint32_t did = 0;
                if (!parseUnsigned(didText, did) || did > 0xFFFF) {
                    scriptError("Invalid DID: " + didText);
                    return;
                }
                uds::appendU16(request, static_cast<std::uint16_t>(did));
            }
            if (request.size() == 1) {
                scriptError("Usage: read F190 [F195 ...]");
                return;
            }
            send(std::move(request));
            return;
        }
        if (command == "write") {
            std::string didText;
            std::string value;
            input >> didText >> value;
            std::uint32_t did = 0;
            if (!parseUnsigned(didText, did) || did > 0xFFFF || value.empty()) {
                scriptError("Usage: write F190 <VIN> OR write <DID> hex:<bytes>");
                return;
            }
            uds::Bytes bytes;
            if (value.rfind("hex:", 0) == 0) {
                const std::string hex = value.substr(4);
                if (hex.empty() || hex.size() % 2 != 0) {
                    scriptError("hex: value must contain complete byte pairs");
                    return;
                }
                for (std::size_t i = 0; i < hex.size(); i += 2) {
                    std::uint32_t byte = 0;
                    if (!parseUnsigned(hex.substr(i, 2), byte) || byte > 0xFF) {
                        scriptError("Invalid hex byte in value");
                        return;
                    }
                    bytes.push_back(static_cast<uds::Byte>(byte));
                }
            } else {
                bytes.assign(value.begin(), value.end());
            }
            uds::Bytes request{0x2E};
            uds::appendU16(request, static_cast<std::uint16_t>(did));
            request.insert(request.end(), bytes.begin(), bytes.end());
            send(std::move(request));
            return;
        }
        if (command == "dtc") {
            std::string operation;
            input >> operation;
            if (operation == "clear") {
                std::string groupText;
                input >> groupText;
                std::uint32_t group = 0xFFFFFF;
                if (!groupText.empty() && (!parseUnsigned(groupText, group) || group > 0xFFFFFF)) {
                    scriptError("DTC group must be a 24-bit hexadecimal value");
                    return;
                }
                uds::Bytes request{0x14};
                uds::appendU24(request, group);
                send(std::move(request));
                return;
            }
            uds::Byte subFunction = 0;
            if (operation == "count") subFunction = 0x01;
            if (operation == "list") subFunction = 0x02;
            if (operation == "supported") subFunction = 0x0A;
            if (subFunction == 0) {
                scriptError("Usage: dtc count|list|supported [mask] | dtc clear [group]");
                return;
            }
            std::string maskText;
            input >> maskText;
            std::uint32_t mask = 0xFF;
            if (!maskText.empty() && (!parseUnsigned(maskText, mask) || mask > 0xFF)) {
                scriptError("DTC status mask must be one byte");
                return;
            }
            send({0x19, subFunction, static_cast<uds::Byte>(mask)});
            return;
        }
        if (command == "tester") {
            std::string mode;
            input >> mode;
            if (mode == "present") send({0x3E, 0x00});
            else if (mode == "quiet") send({0x3E, 0x80});
            else scriptError("Usage: tester present|quiet");
            return;
        }
        if (command == "keepalive") {
            std::string millisecondsText;
            input >> millisecondsText;
            std::uint32_t milliseconds = 0;
            if (!parseUnsigned(millisecondsText, milliseconds, 10) || milliseconds < 100) {
                scriptError("keepalive interval must be at least 100 ms");
                return;
            }
            if (keepaliveTimer_ != 0) loop_.cancelTimer(keepaliveTimer_);
            keepaliveTimer_ = loop_.runEvery(std::chrono::milliseconds(milliseconds), [this] {
                send({0x3E, 0x80});
            });
            std::cout << "TesterPresent keepalive enabled\n";
            if (!interactive_) runNextScript();
            return;
        }
        if (command == "raw") {
            uds::Bytes request;
            std::string byteText;
            while (input >> byteText) {
                std::uint32_t byte = 0;
                if (!parseUnsigned(byteText, byte) || byte > 0xFF) {
                    scriptError("Invalid raw byte: " + byteText);
                    return;
                }
                request.push_back(static_cast<uds::Byte>(byte));
            }
            if (request.empty()) {
                scriptError("Usage: raw 22 F1 90");
                return;
            }
            send(std::move(request));
            return;
        }
        scriptError("Unknown command: " + command + " (try help)");
    }

    diagnet::EventLoop& loop_;
    uds::UdsTcpClient client_;
    bool interactive_;
    bool stdinRegistered_{false};
    std::string stdinBuffer_;
    std::vector<std::string> script_;
    std::size_t scriptIndex_{0};
    diagnet::TimerId keepaliveTimer_{0};
    int exitCode_{0};
};

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::cerr << "Usage: m2_tester <ip> <port> [command ...]\n"
                  << "Example: m2_tester 127.0.0.1 13400 'session extended' unlock 'read F190'\n";
        return 2;
    }
    std::uint32_t port = 0;
    if (!parseUnsigned(argv[2], port, 10) || port == 0 || port > 65535) {
        std::cerr << "Invalid TCP port\n";
        return 2;
    }
    diagnet::Logger::instance().setLevel(diagnet::LogLevel::Warn);
    diagnet::EventLoop loop;
    std::vector<std::string> script;
    for (int i = 3; i < argc; ++i) {
        script.emplace_back(argv[i]);
    }
    TesterShell shell(loop, std::move(script));
    shell.run(argv[1], static_cast<std::uint16_t>(port));
    return shell.exitCode();
}
