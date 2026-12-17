// 固件下载计时工具（基准测试专用）。
// 用法:
//   bench_download tcp  <ip> <port> - <file> <address-hex> [stop-after=N]
//   bench_download doip <ip> <port> <target-hex> <file> <address-hex> [stop-after=N]
//
// 完整走一遍真实刷写流程：扩展会话 -> Seed&Key 解锁 -> 编程会话 ->
// 读 0xF1A0 断点状态 -> 0x34/0x36.../0x37。输出机器可读的一行结果：
//   BENCH_DOWNLOAD path=.. bytes=.. resume_offset=.. blocks=..
//   prep_ms=.. transfer_ms=.. total_ms=.. throughput_kbs=.. result=OK|STOPPED|FAIL
// transfer_ms 从 0x34 发出计时到 0x77 验收完成；resume_offset 为断点协商出的
// 已确认偏移（>0 表示本次跳过了这么多字节的重复传输）。

#include "diagnet/event_loop.hpp"
#include "diagnet/logger.hpp"
#include "doip/client.hpp"
#include "uds/download_client.hpp"
#include "uds/flash.hpp"
#include "uds/security.hpp"
#include "uds/storage.hpp"
#include "uds/tcp_client.hpp"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <memory>
#include <string>

namespace {

using Clock = std::chrono::steady_clock;

bool parseU32(const std::string& text, std::uint32_t& value, int base = 10) {
    if (text.empty()) return false;
    char* end = nullptr;
    errno = 0;
    const unsigned long parsed = std::strtoul(text.c_str(), &end, base);
    if (errno != 0 || end != text.c_str() + text.size()) return false;
    value = static_cast<std::uint32_t>(parsed);
    return true;
}

class BenchTransport {
public:
    using DoneCallback = std::function<void(bool positive, bool transportOk, uds::Bytes response)>;
    virtual ~BenchTransport() = default;
    virtual void connect(const std::string& ip, std::uint16_t port,
                         std::function<void(bool, std::string)> cb) = 0;
    virtual void send(uds::Bytes request, DoneCallback cb) = 0;
};

class TcpTransport : public BenchTransport {
public:
    explicit TcpTransport(diagnet::EventLoop& loop) : client_(loop) {}
    void connect(const std::string& ip, std::uint16_t port,
                 std::function<void(bool, std::string)> cb) override {
        client_.setConnectCallback([cb = std::move(cb)](bool ok, const std::string& error) {
            cb(ok, error);
        });
        client_.connect(ip, port);
    }
    void send(uds::Bytes request, DoneCallback cb) override {
        client_.request(std::move(request), [cb = std::move(cb)](const uds::ClientResult& r) {
            cb(r.positive(), r.transportOk(), r.response);
        });
    }
private:
    uds::UdsTcpClient client_;
};

class DoipTransport : public BenchTransport {
public:
    DoipTransport(diagnet::EventLoop& loop, std::uint16_t target)
        : client_(loop), target_(target) {}
    void connect(const std::string& ip, std::uint16_t port,
                 std::function<void(bool, std::string)> cb) override {
        client_.setConnectCallback([cb = std::move(cb)](bool ok, const std::string& error) {
            cb(ok, error);
        });
        client_.connect(ip, port);
    }
    void send(uds::Bytes request, DoneCallback cb) override {
        client_.request(target_, std::move(request),
                        [cb = std::move(cb)](const doip::ClientResult& r) {
                            cb(r.positive(), r.transportOk(), r.response);
                        });
    }
private:
    doip::Client client_;
    std::uint16_t target_;
};

class DownloadBench {
public:
    DownloadBench(diagnet::EventLoop& loop, std::unique_ptr<BenchTransport> transport,
                  std::string pathLabel, uds::Bytes image, std::uint32_t address,
                  std::size_t stopAfter)
        : loop_(loop), transport_(std::move(transport)), pathLabel_(std::move(pathLabel)),
          image_(std::move(image)), address_(address), stopAfter_(stopAfter) {}

    void run(const std::string& ip, std::uint16_t port) {
        totalStart_ = Clock::now();
        transport_->connect(ip, port, [this](bool ok, const std::string& error) {
            if (!ok) { fail("connect: " + error); return; }
            stepSession();
        });
        loop_.loop();
    }

    int exitCode() const { return exitCode_; }

private:
    void stepSession() {
        transport_->send({0x10, 0x03}, [this](bool positive, bool transportOk, uds::Bytes) {
            if (!transportOk) { fail("session request transport error"); return; }
            if (!positive) { fail("extended session rejected"); return; }
            stepUnlockSeed();
        });
    }

    void stepUnlockSeed() {
        transport_->send({0x27, 0x01}, [this](bool positive, bool transportOk, uds::Bytes response) {
            if (!transportOk) { fail("seed request transport error"); return; }
            if (!positive || response.size() != 6) { fail("request seed rejected"); return; }
            const std::uint32_t seed = uds::readU32(response.data() + 2);
            if (seed == 0) { stepProgramming(); return; } // 已解锁
            uds::Bytes keyRequest{0x27, 0x02};
            uds::appendU32(keyRequest, uds::SecurityAccess::computeKey(seed));
            transport_->send(std::move(keyRequest),
                             [this](bool positive, bool transportOk, uds::Bytes) {
                if (!transportOk || !positive) { fail("send key rejected"); return; }
                stepProgramming();
            });
        });
    }

    void stepProgramming() {
        transport_->send({0x10, 0x02}, [this](bool positive, bool transportOk, uds::Bytes) {
            if (!transportOk || !positive) { fail("programming session rejected"); return; }
            stepReadStatus();
        });
    }

    void stepReadStatus() {
        transport_->send({0x22, 0xF1, 0xA0},
                         [this](bool positive, bool transportOk, uds::Bytes response) {
            if (!transportOk) { fail("read flash status transport error"); return; }
            uds::FlashStatus status;
            if (!positive || response.size() != 22 ||
                uds::readU16(response.data() + 1) != uds::kFlashStatusDid ||
                !uds::decodeFlashStatus(uds::Bytes(response.begin() + 3, response.end()), status)) {
                fail("cannot decode flash status DID");
                return;
            }
            download_ = std::make_unique<uds::DownloadClient>();
            std::string error;
            if (!download_->start(std::move(image_), address_, status, error)) {
                fail("start: " + error);
                return;
            }
            resumeOffset_ = download_->nextOffset();
            stepRequestDownload();
        });
    }

    void stepRequestDownload() {
        transferStart_ = Clock::now();
        transport_->send(download_->makeRequestDownload(),
                         [this](bool positive, bool transportOk, uds::Bytes response) {
            if (!transportOk) { fail("0x34 transport error"); return; }
            std::string error;
            (void)positive;
            if (!download_->acceptRequestDownload(response, error)) { fail("0x34: " + error); return; }
            stepTransfer();
        });
    }

    void stepTransfer() {
        if (download_->nextOffset() == download_->imageSize()) {
            transport_->send(download_->makeTransferExit(),
                             [this](bool positive, bool transportOk, uds::Bytes response) {
                if (!transportOk) { fail("0x37 transport error"); return; }
                std::string error;
                (void)positive;
                if (!download_->acceptTransferExit(response, error)) { fail("0x37: " + error); return; }
                finish(true);
            });
            return;
        }
        if (stopAfter_ != 0 && blocksThisRun_ >= stopAfter_) {
            finish(false);
            return;
        }
        transport_->send(download_->makeTransferData(),
                         [this](bool positive, bool transportOk, uds::Bytes response) {
            if (!transportOk) { fail("0x36 transport error"); return; }
            std::string error;
            (void)positive;
            if (!download_->acceptTransferData(response, error)) { fail("0x36: " + error); return; }
            ++blocksThisRun_;
            stepTransfer();
        });
    }

    void finish(bool completed) {
        const auto now = Clock::now();
        const double transferMs = std::chrono::duration<double, std::milli>(now - transferStart_).count();
        const double totalMs = std::chrono::duration<double, std::milli>(now - totalStart_).count();
        const std::size_t bytes = download_->imageSize();
        const double kbs = transferMs > 0
            ? static_cast<double>(bytes - resumeOffset_) / 1024.0 * 1000.0 / transferMs : 0.0;
        std::cout << "BENCH_DOWNLOAD path=" << pathLabel_
                  << " bytes=" << bytes
                  << " resume_offset=" << resumeOffset_
                  << " blocks=" << blocksThisRun_
                  << " prep_ms=" << (totalMs - transferMs)
                  << " transfer_ms=" << transferMs
                  << " total_ms=" << totalMs
                  << " throughput_kbs=" << kbs
                  << " result=" << (completed ? "OK" : "STOPPED") << '\n';
        loop_.quit();
    }

    void fail(const std::string& message) {
        std::cerr << "BENCH_DOWNLOAD path=" << pathLabel_ << " result=FAIL message=\"" << message << "\"\n";
        exitCode_ = 4;
        loop_.quit();
    }

    diagnet::EventLoop& loop_;
    std::unique_ptr<BenchTransport> transport_;
    std::string pathLabel_;
    uds::Bytes image_;
    std::uint32_t address_;
    std::size_t stopAfter_;
    std::unique_ptr<uds::DownloadClient> download_;
    std::size_t blocksThisRun_{0};
    std::size_t resumeOffset_{0};
    Clock::time_point totalStart_;
    Clock::time_point transferStart_;
    int exitCode_{0};
};

} // namespace

int main(int argc, char** argv) {
    if (argc < 7) {
        std::cerr << "Usage: bench_download <tcp|doip> <ip> <port> <target-hex|-> <file> <address-hex> [stop-after=N]\n";
        return 2;
    }
    const std::string mode = argv[1];
    const std::string ip = argv[2];
    std::uint32_t port = 0, target = 0, address = 0;
    if (!parseU32(argv[3], port) || port == 0 || port > 65535 ||
        !parseU32(argv[6], address, 16)) {
        std::cerr << "Invalid arguments\n";
        return 2;
    }
    const std::string targetText = argv[4];
    const std::string file = argv[5];
    std::uint32_t stopAfter = 0;
    if (argc > 7) {
        const std::string option = argv[7];
        if (option.rfind("stop-after=", 0) != 0 ||
            !parseU32(option.substr(11), stopAfter) || stopAfter == 0) {
            std::cerr << "Invalid option, expected stop-after=N\n";
            return 2;
        }
    }

    diagnet::Logger::instance().setLevel(diagnet::LogLevel::Error);
    diagnet::EventLoop loop;

    std::unique_ptr<BenchTransport> transport;
    std::string pathLabel;
    if (mode == "tcp") {
        transport = std::make_unique<TcpTransport>(loop);
        pathLabel = "tcp-direct";
    } else if (mode == "doip") {
        if (!parseU32(targetText, target, 16) || target > 0xFFFF) {
            std::cerr << "Invalid DoIP target\n";
            return 2;
        }
        transport = std::make_unique<DoipTransport>(loop, static_cast<std::uint16_t>(target));
        pathLabel = target == 0x0001 ? "doip-ecuA" : target == 0x0002 ? "doip-isotp-ecuB"
                    : "doip-0x" + targetText;
    } else {
        std::cerr << "mode must be tcp or doip\n";
        return 2;
    }

    uds::Bytes image;
    std::string error;
    if (!uds::storage::readFile(file, image, error) || image.empty()) {
        std::cerr << "Cannot read firmware image: " << error << '\n';
        return 2;
    }

    DownloadBench bench(loop, std::move(transport), pathLabel, std::move(image), address, stopAfter);
    bench.run(ip, static_cast<std::uint16_t>(port));
    return bench.exitCode();
}
