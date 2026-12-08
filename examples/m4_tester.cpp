#include "diagnet/event_loop.hpp"
#include "diagnet/logger.hpp"
#include "doip/client.hpp"
#include "uds/download_client.hpp"
#include "uds/flash.hpp"
#include "uds/security.hpp"
#include "uds/storage.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <sys/epoll.h>
#include <unistd.h>
#include <vector>

namespace {

std::string trim(std::string value) {
    const auto first = std::find_if_not(value.begin(), value.end(), [](unsigned char c) { return std::isspace(c); });
    const auto last = std::find_if_not(value.rbegin(), value.rend(), [](unsigned char c) { return std::isspace(c); }).base();
    return first >= last ? std::string{} : std::string(first, last);
}

bool parseUnsigned(const std::string& text, std::uint32_t& value, int base = 16) {
    if (text.empty()) return false;
    char* end = nullptr;
    errno = 0;
    const unsigned long parsed = std::strtoul(text.c_str(), &end, base);
    if (errno != 0 || end != text.c_str() + text.size() || parsed > 0xFFFFFFFFUL) return false;
    value = static_cast<std::uint32_t>(parsed);
    return true;
}

class TesterShell {
public:
    TesterShell(diagnet::EventLoop& loop, std::uint16_t target, std::vector<std::string> script)
        : loop_(loop), client_(loop), target_(target), interactive_(script.empty()), script_(std::move(script)) {
        client_.setConnectCallback([this](bool ok, const std::string& error) { onConnect(ok, error); });
        client_.setIdleCallback([this] { onIdle(); });
    }

    void run(const std::string& ip, std::uint16_t port) {
        if (interactive_) {
            const int flags = ::fcntl(STDIN_FILENO, F_GETFL, 0);
            ::fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);
            loop_.addFd(STDIN_FILENO, EPOLLIN, [this](std::uint32_t events) { onStdin(events); });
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
            "  target 0001|0002               ECU-A (Ethernet) / ECU-B (CAN)\n"
            "  session default|extended|programming\n"
            "  unlock                         request seed and submit demo key\n"
            "  read F190 [F195 ...]           read DID(s), hex\n"
            "  write F190 <17-char-VIN>       write VIN (extended + unlocked)\n"
            "  write <DID> hex:<bytes>        write raw DID bytes\n"
            "  dtc count|list|supported [mask]\n"
            "  dtc clear [FFFFFF]             clear group/all (extended + unlocked)\n"
            "  download <file> <address-hex> [stop-after=N] [bad-crc]\n"
            "                                 download/resume firmware in programming session\n"
            "  flash status                   read ECU download checkpoint (DID F1A0)\n"
            "  flash abort                    discard staging image, keep active firmware\n"
            "  tester present|quiet           TesterPresent\n"
            "  keepalive <milliseconds>       periodic quiet TesterPresent\n"
            "  sleep <milliseconds>           scripted delay\n"
            "  raw 22 F1 90                   raw UDS request, hex\n"
            "  help | quit\n";
    }

    void onStdin(std::uint32_t events) {
        if ((events & (EPOLLERR | EPOLLHUP)) != 0) {
            loop_.removeFd(STDIN_FILENO);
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
                return;
            } else if (errno == EINTR) {
                continue;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return;
            } else {
                loop_.removeFd(STDIN_FILENO);
                return;
            }
        }
    }

    void onConnect(bool ok, const std::string& error) {
        if (!ok) {
            std::cerr << "DoIP connection/routing activation failed: " << error << '\n';
            exitCode_ = 1;
            loop_.quit();
            return;
        }
        std::cout << "DoIP routing activated; target=0x" << std::hex << std::setw(4)
                  << std::setfill('0') << target_ << std::dec << '\n';
        if (!interactive_) runNextScript();
    }

    void onIdle() {
        if (!interactive_) runNextScript();
    }

    void runNextScript() {
        if (exitCode_ != 0) { loop_.quit(); return; }
        if (scriptIndex_ < script_.size()) execute(script_[scriptIndex_++]);
        else loop_.quit();
    }

    void scriptError(const std::string& message) {
        std::cerr << message << '\n';
        if (!interactive_) {
            exitCode_ = 2;
            loop_.quit();
        }
    }

    void send(uds::Bytes request) {
        sendWithCallback(std::move(request), [this](const doip::ClientResult& result) {
            printResult(result);
            if (!interactive_ && !result.transportOk()) {
                exitCode_ = 3;
                loop_.quit();
            }
        });
    }

    void sendWithCallback(uds::Bytes request, doip::Client::ResponseCallback callback) {
        std::cout << "> " << uds::hexString(request) << '\n';
        client_.request(target_, std::move(request), std::move(callback));
    }

    static void printResult(const doip::ClientResult& result) {
        if (!result.transportOk()) {
            std::cerr << "Transport error (" << doip::clientErrorName(result.error)
                      << "): " << result.message << '\n';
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
        const auto& response = result.response;
        if (result.positive() && response[0] == 0x62 && response.size() == 22 &&
            uds::readU16(response.data() + 1) == uds::kFlashStatusDid) {
            uds::FlashStatus status;
            if (uds::decodeFlashStatus(uds::Bytes(response.begin() + 3, response.end()), status)) {
                std::cout << "  flash state=" << static_cast<unsigned>(status.state)
                          << " address=0x" << std::hex << status.address
                          << " received=" << std::dec << status.receivedSize << '/' << status.totalSize
                          << " next-block=" << static_cast<unsigned>(status.nextBlockCounter)
                          << " crc=0x" << std::hex << status.receivedCrc << std::dec << '\n';
            }
        } else if (result.positive() && response[0] == 0x50 && response.size() >= 6) {
            std::cout << "  P2=" << uds::readU16(response.data() + 2)
                      << "ms P2*=" << uds::readU16(response.data() + 4) * 10 << "ms\n";
        } else if (result.positive() && response[0] == 0x62 && response.size() >= 3) {
            const uds::Bytes value(response.begin() + 3, response.end());
            const bool printable = std::all_of(value.begin(), value.end(), [](uds::Byte b) { return b >= 0x20 && b <= 0x7E; });
            if (printable) std::cout << "  DID value = " << std::string(value.begin(), value.end()) << '\n';
        } else if (result.positive() && response[0] == 0x59 && response.size() >= 3) {
            if (response[1] == 0x01 && response.size() >= 6) {
                std::cout << "  matching DTC count = " << uds::readU16(response.data() + 4) << '\n';
            } else if ((response[1] == 0x02 || response[1] == 0x0A) && (response.size() - 3) % 4 == 0) {
                for (std::size_t offset = 3; offset + 4 <= response.size(); offset += 4) {
                    std::cout << "  DTC=0x" << std::hex << std::uppercase << std::setw(6) << std::setfill('0')
                              << uds::readU24(response.data() + offset) << " status=0x" << std::setw(2)
                              << static_cast<unsigned>(response[offset + 3]) << std::dec << '\n';
                }
            }
        }
    }

    void failDownload(const std::string& message) {
        std::cerr << "Download failed: " << message << '\n';
        download_.reset();
        pendingImage_.clear();
        if (!interactive_) {
            exitCode_ = 4;
            loop_.quit();
        }
    }

    void sendNextDownloadStep() {
        if (!download_) return;
        if (download_->nextOffset() == download_->imageSize()) {
            sendWithCallback(download_->makeTransferExit(downloadBadCrc_), [this](const doip::ClientResult& result) {
                printResult(result);
                if (!result.transportOk()) { failDownload(result.message); return; }
                std::string error;
                if (!download_->acceptTransferExit(result.response, error)) { failDownload(error); return; }
                std::cout << "Firmware committed: " << download_->imageSize()
                          << " bytes, CRC32=0x" << std::hex << download_->imageCrc() << std::dec << '\n';
                download_.reset();
            });
            return;
        }
        if (downloadStopAfter_ != 0 && downloadBlocksThisRun_ >= downloadStopAfter_) {
            std::cout << "Download paused after " << downloadBlocksThisRun_
                      << " newly acknowledged block(s); ECU offset=" << download_->nextOffset()
                      << ", next-block=" << static_cast<unsigned>(download_->nextBlockCounter()) << '\n';
            download_.reset();
            return;
        }
        sendWithCallback(download_->makeTransferData(), [this](const doip::ClientResult& result) {
            printResult(result);
            if (!result.transportOk()) { failDownload(result.message); return; }
            std::string error;
            if (!download_->acceptTransferData(result.response, error)) { failDownload(error); return; }
            ++downloadBlocksThisRun_;
            if (downloadBlocksThisRun_ % 16 == 0 || download_->nextOffset() == download_->imageSize()) {
                std::cout << "  progress=" << download_->nextOffset() << '/' << download_->imageSize()
                          << " next-block=" << static_cast<unsigned>(download_->nextBlockCounter()) << '\n';
            }
            sendNextDownloadStep();
        });
    }

    void beginDownload() {
        sendWithCallback({0x22, 0xF1, 0xA0}, [this](const doip::ClientResult& result) {
            printResult(result);
            if (!result.transportOk()) { failDownload(result.message); return; }
            uds::FlashStatus status;
            if (!result.positive() || result.response.size() != 22 ||
                uds::readU16(result.response.data() + 1) != uds::kFlashStatusDid ||
                !uds::decodeFlashStatus(uds::Bytes(result.response.begin() + 3, result.response.end()), status)) {
                failDownload("cannot decode ECU flash status DID");
                return;
            }
            std::string error;
            if (!download_->start(std::move(pendingImage_), downloadAddress_, status, error)) {
                failDownload(error);
                return;
            }
            std::cout << "Download checkpoint: offset=" << download_->nextOffset()
                      << ", next-block=" << static_cast<unsigned>(download_->nextBlockCounter()) << '\n';
            sendWithCallback(download_->makeRequestDownload(), [this](const doip::ClientResult& downloadResult) {
                printResult(downloadResult);
                if (!downloadResult.transportOk()) { failDownload(downloadResult.message); return; }
                std::string responseError;
                if (!download_->acceptRequestDownload(downloadResult.response, responseError)) {
                    failDownload(responseError);
                    return;
                }
                std::cout << "ECU maxNumberOfBlockLength=" << download_->maxBlockLength() << '\n';
                sendNextDownloadStep();
            });
        });
    }

    void execute(const std::string& line) {
        std::istringstream input(line);
        std::string command;
        input >> command;
        if (command.empty()) return;
        if (command == "help") {
            printHelp();
            if (!interactive_) runNextScript();
            return;
        }
        if (command == "quit") {
            loop_.quit();
            return;
        }
        if (command == "target") {
            std::string text;
            input >> text;
            std::uint32_t target = 0;
            if (!parseUnsigned(text, target) || target > 0xFFFF) {
                scriptError("Usage: target 0001|0002");
                return;
            }
            target_ = static_cast<std::uint16_t>(target);
            std::cout << "Target logical address = 0x" << std::hex << target_ << std::dec << '\n';
            if (!interactive_) runNextScript();
            return;
        }
        if (command == "session") {
            std::string name;
            input >> name;
            uds::Byte sub = name == "default" ? 0x01 : name == "programming" ? 0x02 : name == "extended" ? 0x03 : 0;
            if (sub == 0) { scriptError("Usage: session default|extended|programming"); return; }
            send({0x10, sub});
            return;
        }
        if (command == "unlock") {
            sendWithCallback({0x27, 0x01}, [this](const doip::ClientResult& result) {
                printResult(result);
                if (!result.transportOk()) {
                    if (!interactive_) { exitCode_ = 3; loop_.quit(); }
                    return;
                }
                if (!result.positive() || result.response.size() != 6) return;
                const std::uint32_t seed = uds::readU32(result.response.data() + 2);
                std::cout << "  seed=0x" << std::hex << seed << std::dec << '\n';
                if (seed == 0) { std::cout << "  already unlocked\n"; return; }
                uds::Bytes key{0x27, 0x02};
                uds::appendU32(key, uds::SecurityAccess::computeKey(seed));
                send(std::move(key));
            });
            return;
        }
        if (command == "read") {
            uds::Bytes request{0x22};
            std::string text;
            while (input >> text) {
                std::uint32_t did = 0;
                if (!parseUnsigned(text, did) || did > 0xFFFF) { scriptError("Invalid DID: " + text); return; }
                uds::appendU16(request, static_cast<std::uint16_t>(did));
            }
            if (request.size() == 1) { scriptError("Usage: read F190 [F195 ...]"); return; }
            send(std::move(request));
            return;
        }
        if (command == "write") {
            std::string didText, value;
            input >> didText >> value;
            std::uint32_t did = 0;
            if (!parseUnsigned(didText, did) || did > 0xFFFF || value.empty()) {
                scriptError("Usage: write F190 <VIN> OR write <DID> hex:<bytes>");
                return;
            }
            uds::Bytes bytes;
            if (value.rfind("hex:", 0) == 0) {
                const std::string hex = value.substr(4);
                if (hex.empty() || hex.size() % 2 != 0) { scriptError("hex value needs complete byte pairs"); return; }
                for (std::size_t i = 0; i < hex.size(); i += 2) {
                    std::uint32_t byte = 0;
                    if (!parseUnsigned(hex.substr(i, 2), byte) || byte > 0xFF) { scriptError("Invalid hex byte"); return; }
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
        if (command == "download") {
            if (download_) { scriptError("A download is already active"); return; }
            std::string path, addressText;
            input >> path >> addressText;
            std::uint32_t address = 0;
            if (path.empty() || addressText.empty() || !parseUnsigned(addressText, address)) {
                scriptError("Usage: download <file> <address-hex> [stop-after=N] [bad-crc]");
                return;
            }
            downloadStopAfter_ = 0;
            downloadBlocksThisRun_ = 0;
            downloadBadCrc_ = false;
            std::string option;
            while (input >> option) {
                if (option == "bad-crc") {
                    downloadBadCrc_ = true;
                } else if (option.rfind("stop-after=", 0) == 0) {
                    std::uint32_t count = 0;
                    if (!parseUnsigned(option.substr(11), count, 10) || count == 0) {
                        scriptError("stop-after must be a positive decimal block count");
                        return;
                    }
                    downloadStopAfter_ = count;
                } else {
                    scriptError("Unknown download option: " + option);
                    return;
                }
            }
            std::string error;
            if (!uds::storage::readFile(path, pendingImage_, error) || pendingImage_.empty()) {
                scriptError("Cannot read a non-empty firmware image: " + error);
                return;
            }
            downloadAddress_ = address;
            download_ = std::make_unique<uds::DownloadClient>();
            beginDownload();
            return;
        }
        if (command == "flash") {
            std::string operation;
            input >> operation;
            if (operation == "status") send({0x22, 0xF1, 0xA0});
            else if (operation == "abort") send({0x37, 0xFF});
            else scriptError("Usage: flash status|abort");
            return;
        }
        if (command == "dtc") {
            std::string operation;
            input >> operation;
            if (operation == "clear") {
                std::string text;
                input >> text;
                std::uint32_t group = 0xFFFFFF;
                if (!text.empty() && (!parseUnsigned(text, group) || group > 0xFFFFFF)) { scriptError("Invalid DTC group"); return; }
                uds::Bytes request{0x14};
                uds::appendU24(request, group);
                send(std::move(request));
                return;
            }
            const uds::Byte sub = operation == "count" ? 0x01 : operation == "list" ? 0x02 : operation == "supported" ? 0x0A : 0;
            if (sub == 0) { scriptError("Usage: dtc count|list|supported [mask]"); return; }
            std::string text;
            input >> text;
            std::uint32_t mask = 0xFF;
            if (!text.empty() && (!parseUnsigned(text, mask) || mask > 0xFF)) { scriptError("Invalid DTC mask"); return; }
            send({0x19, sub, static_cast<uds::Byte>(mask)});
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
        if (command == "keepalive" || command == "sleep") {
            std::string text;
            input >> text;
            std::uint32_t milliseconds = 0;
            if (!parseUnsigned(text, milliseconds, 10) || milliseconds < 100) { scriptError("Interval must be at least 100 ms"); return; }
            if (command == "keepalive") {
                if (keepaliveTimer_ != 0) loop_.cancelTimer(keepaliveTimer_);
                keepaliveTimer_ = loop_.runEvery(std::chrono::milliseconds(milliseconds), [this] { send({0x3E, 0x80}); });
                std::cout << "TesterPresent keepalive enabled\n";
                if (!interactive_) runNextScript();
            } else if (interactive_) {
                loop_.runAfter(std::chrono::milliseconds(milliseconds), [] {});
            } else {
                loop_.runAfter(std::chrono::milliseconds(milliseconds), [this] { runNextScript(); });
            }
            return;
        }
        if (command == "raw") {
            uds::Bytes request;
            std::string text;
            while (input >> text) {
                std::uint32_t byte = 0;
                if (!parseUnsigned(text, byte) || byte > 0xFF) { scriptError("Invalid raw byte: " + text); return; }
                request.push_back(static_cast<uds::Byte>(byte));
            }
            if (request.empty()) { scriptError("Usage: raw 22 F1 90"); return; }
            send(std::move(request));
            return;
        }
        scriptError("Unknown command: " + command + " (try help)");
    }

    std::unique_ptr<uds::DownloadClient> download_;
    uds::Bytes pendingImage_;
    std::uint32_t downloadAddress_{0};
    std::size_t downloadStopAfter_{0};
    std::size_t downloadBlocksThisRun_{0};
    bool downloadBadCrc_{false};
    diagnet::EventLoop& loop_;
    doip::Client client_;
    std::uint16_t target_;
    bool interactive_;
    std::string stdinBuffer_;
    std::vector<std::string> script_;
    std::size_t scriptIndex_{0};
    diagnet::TimerId keepaliveTimer_{0};
    int exitCode_{0};
};

} // namespace

int main(int argc, char** argv) {
    if (argc < 4) {
        std::cerr << "Usage: m4_tester <ip> <port> <target-hex> [command ...]\n"
                  << "Example: m4_tester 127.0.0.1 13400 0002 'session extended' unlock 'write F190 LSVAU2180N2000002' 'read F190'\n";
        return 2;
    }
    std::uint32_t port = 0, target = 0;
    if (!parseUnsigned(argv[2], port, 10) || port == 0 || port > 65535 ||
        !parseUnsigned(argv[3], target, 16) || target > 0xFFFF) {
        std::cerr << "Invalid TCP port or target logical address\n";
        return 2;
    }
    diagnet::Logger::instance().setLevel(diagnet::LogLevel::Warn);
    diagnet::EventLoop loop;
    std::vector<std::string> script;
    for (int i = 4; i < argc; ++i) script.emplace_back(argv[i]);
    TesterShell shell(loop, static_cast<std::uint16_t>(target), std::move(script));
    shell.run(argv[1], static_cast<std::uint16_t>(port));
    return shell.exitCode();
}
