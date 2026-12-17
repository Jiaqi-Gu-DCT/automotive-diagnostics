// 并发 UDS 延迟压测工具（基准测试专用，非诊断仪）。
// 用法:
//   bench_uds_latency tcp  <ip> <port> <clients> <requests_per_client> [csv_path]
//   bench_uds_latency doip <ip> <port> <clients> <requests_per_client> <target-hex> [csv_path]
//
// 每个 client 独立连接（DoIP 模式使用递增的诊断仪逻辑地址 0x0E80+i），
// 先做一次不计时的 10 03 扩展会话预热，随后串行发出 requests_per_client 次
// 22 F1 90（读 VIN），逐请求记录往返延迟，最后输出 P50/P95/P99 与吞吐量。
// 所有 client 跑在同一个 EventLoop 线程内，避免测量线程切换开销。

#include "diagnet/event_loop.hpp"
#include "diagnet/logger.hpp"
#include "doip/client.hpp"
#include "uds/tcp_client.hpp"
#include "uds/security.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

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

// 传输抽象：让同一套压测逻辑跑在 TCP 直连与 DoIP 两种客户端上。
class BenchTransport {
public:
    using DoneCallback = std::function<void(bool positive, bool transportOk)>;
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
        client_.request(std::move(request), [cb = std::move(cb)](const uds::ClientResult& result) {
            cb(result.positive(), result.transportOk());
        });
    }

private:
    uds::UdsTcpClient client_;
};

class DoipTransport : public BenchTransport {
public:
    DoipTransport(diagnet::EventLoop& loop, std::uint16_t testerAddress, std::uint16_t target)
        : client_(loop, testerAddress), target_(target) {}

    void connect(const std::string& ip, std::uint16_t port,
                 std::function<void(bool, std::string)> cb) override {
        client_.setConnectCallback([cb = std::move(cb)](bool ok, const std::string& error) {
            cb(ok, error);
        });
        client_.connect(ip, port);
    }

    void send(uds::Bytes request, DoneCallback cb) override {
        client_.request(target_, std::move(request),
                        [cb = std::move(cb)](const doip::ClientResult& result) {
                            cb(result.positive(), result.transportOk());
                        });
    }

private:
    doip::Client client_;
    std::uint16_t target_;
};

struct BenchState {
    diagnet::EventLoop& loop;
    std::vector<double> latenciesUs;
    std::size_t transportErrors{0};
    std::size_t negativeResponses{0};
    std::size_t workersRemaining{0};
    Clock::time_point measureStart;
    Clock::time_point measureEnd;
    bool measureStarted{false};

    explicit BenchState(diagnet::EventLoop& eventLoop) : loop(eventLoop) {}
};

class Worker {
public:
    Worker(BenchState& state, std::unique_ptr<BenchTransport> transport, int measuredRequests)
        : state_(state), transport_(std::move(transport)), remaining_(measuredRequests) {}

    void start(const std::string& ip, std::uint16_t port) {
        transport_->connect(ip, port, [this](bool ok, const std::string& error) {
            if (!ok) {
                std::cerr << "connect failed: " << error << '\n';
                ++state_.transportErrors;
                workerDone();
                return;
            }
            // 预热：扩展会话，不计入统计。
            transport_->send({0x10, 0x03}, [this](bool, bool transportOk) {
                if (!transportOk) {
                    ++state_.transportErrors;
                    workerDone();
                    return;
                }
                sendMeasured();
            });
        });
    }

private:
    void sendMeasured() {
        if (remaining_ <= 0) {
            workerDone();
            return;
        }
        requestStart_ = Clock::now();
        transport_->send({0x22, 0xF1, 0x90}, [this](bool positive, bool transportOk) {
            const auto now = Clock::now();
            if (!state_.measureStarted) {
                state_.measureStarted = true;
                state_.measureStart = requestStart_;
            }
            state_.measureEnd = now;
            if (!transportOk) {
                ++state_.transportErrors;
            } else if (!positive) {
                ++state_.negativeResponses;
            } else {
                state_.latenciesUs.push_back(
                    std::chrono::duration<double, std::micro>(now - requestStart_).count());
            }
            --remaining_;
            if (remaining_ > 0 && transportOk) {
                sendMeasured();
            } else {
                workerDone();
            }
        });
    }

    void workerDone() {
        if (--state_.workersRemaining == 0) {
            state_.loop.quit();
        }
    }

    BenchState& state_;
    std::unique_ptr<BenchTransport> transport_;
    int remaining_;
    Clock::time_point requestStart_;
};

double percentile(const std::vector<double>& sorted, double p) {
    if (sorted.empty()) return 0.0;
    const double rank = p / 100.0 * static_cast<double>(sorted.size());
    std::size_t index = static_cast<std::size_t>(rank);
    if (index >= sorted.size()) index = sorted.size() - 1;
    return sorted[index];
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 6) {
        std::cerr << "Usage: bench_uds_latency <tcp|doip> <ip> <port> <clients> <requests> [target-hex] [csv]\n";
        return 2;
    }
    const std::string mode = argv[1];
    const std::string ip = argv[2];
    std::uint32_t port = 0, clients = 0, requests = 0, target = 0x0001;
    if (!parseU32(argv[3], port) || port == 0 || port > 65535 ||
        !parseU32(argv[4], clients) || clients == 0 || clients > 500 ||
        !parseU32(argv[5], requests) || requests == 0) {
        std::cerr << "Invalid arguments\n";
        return 2;
    }
    std::size_t argIndex = 6;
    if (mode == "doip") {
        if (argc > 6 && (!parseU32(argv[6], target, 16) || target > 0xFFFF)) {
            std::cerr << "Invalid DoIP target address\n";
            return 2;
        }
        argIndex = 7;
    } else if (mode != "tcp") {
        std::cerr << "mode must be tcp or doip\n";
        return 2;
    }
    const std::string csvPath = argc > static_cast<int>(argIndex) ? argv[argIndex] : "";

    diagnet::Logger::instance().setLevel(diagnet::LogLevel::Error);
    diagnet::EventLoop loop;
    BenchState state(loop);
    state.latenciesUs.reserve(static_cast<std::size_t>(clients) * requests);
    state.workersRemaining = clients;

    std::vector<std::unique_ptr<Worker>> workers;
    workers.reserve(clients);
    for (std::uint32_t i = 0; i < clients; ++i) {
        std::unique_ptr<BenchTransport> transport;
        if (mode == "doip") {
            // 每个压测客户端使用不同的诊断仪逻辑地址，避免网关路由激活冲突。
            transport = std::make_unique<DoipTransport>(
                loop, static_cast<std::uint16_t>(0x0E80 + i), static_cast<std::uint16_t>(target));
        } else {
            transport = std::make_unique<TcpTransport>(loop);
        }
        auto worker = std::make_unique<Worker>(state, std::move(transport), static_cast<int>(requests));
        worker->start(ip, static_cast<std::uint16_t>(port));
        workers.push_back(std::move(worker));
    }

    // 看门狗：防止异常情况下压测永不退出。
    loop.runAfter(std::chrono::minutes(10), [&loop] { loop.quit(); });
    loop.loop();

    std::vector<double> sorted = state.latenciesUs;
    std::sort(sorted.begin(), sorted.end());
    double sum = 0;
    for (double v : sorted) sum += v;
    const double avg = sorted.empty() ? 0.0 : sum / static_cast<double>(sorted.size());
    const double wallMs = state.measureStarted
        ? std::chrono::duration<double, std::milli>(state.measureEnd - state.measureStart).count()
        : 0.0;
    const double rps = wallMs > 0 ? static_cast<double>(sorted.size()) * 1000.0 / wallMs : 0.0;

    const double p50 = percentile(sorted, 50);
    const double p95 = percentile(sorted, 95);
    const double p99 = percentile(sorted, 99);
    const double minV = sorted.empty() ? 0.0 : sorted.front();
    const double maxV = sorted.empty() ? 0.0 : sorted.back();

    std::cout << "mode=" << mode;
    if (mode == "doip") std::cout << " target=0x" << std::hex << target << std::dec;
    std::cout << " clients=" << clients << " requests_per_client=" << requests
              << " ok=" << sorted.size() << " nrc=" << state.negativeResponses
              << " transport_errors=" << state.transportErrors << '\n';
    std::cout << "latency_us min=" << minV << " avg=" << avg << " p50=" << p50
              << " p95=" << p95 << " p99=" << p99 << " max=" << maxV << '\n';
    std::cout << "wall_ms=" << wallMs << " throughput_rps=" << rps << '\n';

    if (!csvPath.empty()) {
        std::ofstream csv(csvPath, std::ios::app);
        csv << mode << ",0x" << std::hex << target << std::dec << ',' << clients << ',' << requests
            << ',' << sorted.size() << ',' << state.negativeResponses << ',' << state.transportErrors
            << ',' << minV << ',' << avg << ',' << p50 << ',' << p95 << ',' << p99 << ',' << maxV
            << ',' << wallMs << ',' << rps << '\n';
    }
    return state.transportErrors > 0 ? 1 : 0;
}
