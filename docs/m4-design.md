# M4：DoIP 网关 + ISO-TP 转发

## 1. 范围与结论

本模块在既有 M1（单 Reactor 网络底座）和 M2（传输无关 UDS 核心）上新增：

- DoIP/TCP 诊断接入、路由激活、Alive Check、诊断 ACK/NACK。
- 以太网侧 ECU-A 与 CAN 侧 ECU-B 的逻辑地址路由。
- 经典 CAN 普通物理寻址下的 ISO-TP 单帧、首帧、连续帧和流控帧。
- 基于 Linux `CAN_RAW` 的非阻塞 SocketCAN 收发和真实 `vcan0` 联调。
- DoIP 网络 EventLoop 与 CAN EventLoop 双线程协作。
- CAN 超时清理、断链恢复、协议异常与自动化测试。

**M3 固件刷写明确不在本模块内。** 当前没有实现 `0x34/0x36/0x37`，也不宣称完成固件刷写。M5 SOME/IP 同样不在本轮范围。

## 2. 总体结构

```text
m4_tester
    | DoIP/TCP（ISO 13400 通用头 + UDS payload）
    v
+---------------------- DoIP Gateway ----------------------+
| 网络线程 EventLoop                                       |
|   - TCP/DoIP 编解码、路由激活、Alive Check               |
|   - 目标地址路由、诊断 ACK/NACK、CAN 路由超时             |
|   - ECU-A：每条 tester 连接一个 uds::UdsServer            |
|                                                         |
| 跨线程任务只通过 EventLoop::runInLoop() 提交               |
|                                                         |
| CAN 工作线程 EventLoop                                   |
|   - isotp::Transport 分帧/重组/流控                       |
|   - SocketCanChannel 非阻塞 CAN_RAW I/O                   |
+----------------------------------------------------------+
    | 0x7E0 / 0x7E8，vcan0
    v
m4_can_ecu（ECU-B：isotp::Endpoint + uds::UdsServer）
```

M1/M2 业务源码未被改写。M2 的“4 字节长度 + UDS”私有 TCP 分帧仍只用于 M2 直连测试；M4 使用的是独立 `doip::Decoder`，二者没有混用。

## 3. 地址和协议 profile

| 项目 | 值 |
|---|---|
| 诊断仪逻辑地址 | `0x0E80`（配置文件十进制 3712） |
| 网关 DoIP 逻辑地址 | `0x0000` |
| ECU-A（以太网侧） | `0x0001` |
| ECU-B（CAN 侧） | `0x0002` |
| 网关 → ECU-B CAN ID | `0x7E0` |
| ECU-B → 网关 CAN ID | `0x7E8` |
| DoIP 端口 | 默认 `13400` |
| DoIP 通用头版本 | `0x02`，反码 `0xFD` |
| ISO-TP 寻址 | 经典 CAN、11 位标准 ID、普通物理寻址 |
| 最大 UDS payload | 4095 字节（12 位 ISO-TP 长度） |

### DoIP 已实现报文

| Payload type | 含义 |
|---|---|
| `0x0000` | 通用头负确认 |
| `0x0005/0x0006` | 路由激活请求/响应 |
| `0x0007/0x0008` | Alive Check 请求/响应 |
| `0x8001` | 诊断请求和诊断响应 |
| `0x8002/0x8003` | 诊断正/负确认 |

诊断请求接受后，ACK 中的源/目标地址相对请求反向回填。ECU 返回的 UDS 响应使用独立 `0x8001` 报文，不能与 DoIP ACK 混为一谈。

当前 profile 不包含 UDP 车辆发现、TLS、OEM 认证/确认回调、DoIP 0x03 版本、功能寻址、扩展/混合 ISO-TP 寻址和 CAN FD 长帧转义。这些是有意限定，不应在面试中声称“完整支持所有 ISO 13400/15765 功能”。

## 4. ISO-TP 状态机

`isotp::Transport` 将 TX 与 RX 状态分开管理：

- `SF`：1～7 字节，单帧发送，项目发送端统一补足 8 字节并以 `0x00` 填充。
- `FF`：超过 7 字节时发送，携带 12 位总长度和首 6 字节数据。
- `FC`：支持 CTS、WAIT、OVERFLOW；发送端执行接收方给出的 BS 和 STmin。
- `CF`：序号从 1 开始，按 `0x0F` 回绕；接收端检查错序并丢弃不完整重组状态。
- `BS=0`：不再按块暂停；非零 BS 在每个完整块后等待下一张 CTS。
- `STmin=0x00～0x7F`：0～127 ms；`0xF1～0xF9`：100～900 μs。
- M1 定时器为毫秒分辨率，因此微秒 STmin 向上取整为 1 ms，保证不会低于协议要求的最小间隔。
- TX 实现 N_Bs 流控等待超时、WAIT 帧数量限制和链路错误退出。
- RX 实现 N_Cr 连续帧等待超时、长度上限和 FC OVERFLOW。

CAN socket 的短写、`EAGAIN` 和输出队列由 `SocketCanChannel` 处理。当前没有用阻塞 `write()` 占用 EventLoop。

## 5. 路由、会话和超时语义

- 每条 DoIP 连接必须先完成路由激活，诊断报文才会被处理。
- 每条连接拥有独立 ECU-A UDS 会话/安全状态；DID/DTC 是 ECU 级共享数据。
- ECU-B 是独立进程，复用同一个 `uds::UdsServer` 核心，持久化目录与 ECU-A 分离。
- 每条 tester 连接最多一个 CAN 在途请求；当前单个 CAN channel 最多一个总在途请求，防止响应串线。
- 通道忙时返回 DoIP diagnostic NACK `0x05`，而不是无界堆积请求。
- 普通请求收到最终响应后清理路由；`NRC 0x78` 会转发给 tester，并延长网关等待时间。
- 对带抑制正响应位的 `0x10/0x27/0x3E`，DoIP ACK 后不再等待不存在的 UDS 正响应。
- CAN 超时后清理旧路由，保持 DoIP 连接可用。**网关不会编造 UDS 响应**；tester 按 P2/P2* 判定超时，后续可重新请求。
- tester 断开会立即取消其 CAN 路由和定时器，迟到的 CAN 响应会被忽略。

Alive Check 的 5 s 不活动时间和 2 s 响应超时是便于实验的项目配置，不应声称为所有车型统一采用的标准默认值。

## 6. 目录

```text
include/doip/
  protocol.hpp       DoIP 常量、通用头、诊断编解码与流拆包
  client.hpp         DoIP tester 客户端
  can_worker.hpp     CAN EventLoop 工作线程
  gateway.hpp        双线程路由网关
include/isotp/
  codec.hpp          SF/FF/CF/FC 编解码
  transport.hpp      ISO-TP TX/RX 状态机
  socket_can.hpp     非阻塞 CAN_RAW 通道
  endpoint.hpp       SocketCAN 与 ISO-TP 的组合节点
src/doip/            上述 DoIP 实现
src/isotp/           上述 ISO-TP 实现
examples/
  m4_gateway.cpp     网关与 ECU-A
  m4_can_ecu.cpp     ECU-B
  m4_tester.cpp      交互式/脚本化 DoIP 诊断仪
config/
  m4_gateway.ini
  m4_can_ecu.ini
tests/
  test_doip_protocol.cpp
  test_doip_client.cpp
  test_isotp.cpp
scripts/
  setup_vcan.sh
  m4_smoke.sh
```

## 7. 构建与运行

在 Ubuntu 项目根目录执行：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j2
./scripts/setup_vcan.sh
```

分别打开三个终端：

```bash
./build/m4_can_ecu config/m4_can_ecu.ini
./build/m4_gateway config/m4_gateway.ini
./build/m4_tester 127.0.0.1 13400 0002
```

CAN 侧 ECU-B 的完整脚本示例：

```bash
./build/m4_tester 127.0.0.1 13400 0002 \
  'read F190' 'dtc list' 'session extended' unlock \
  'write F190 LSVAU2180N2000002' 'read F190' \
  'tester present' 'tester quiet'
```

以太网侧 ECU-A：

```bash
./build/m4_tester 127.0.0.1 13400 0001 'read F190' 'dtc supported'
```

若原有 `m2_ecu` 正在监听 13400，应先停止它，或为 M4 临时配置另一个端口；不要同时让两个服务绑定同一地址和端口。

自动化测试：

```bash
cd build
ctest --output-on-failure
```

抓包需要相应权限：

```bash
sudo tcpdump -i vcan0 -nn -vv -XX
```

vcan 抓包通常同时显示 outgoing 和 incoming 两条记录，所以同一 CAN 帧出现两次不代表应用重复发送。

## 8. 2026-12-03 实测记录

环境：Ubuntu 20.04.6、Linux 5.4、真实内核 `vcan0`，不是 Windows 模拟结果。

- CTest：M1 8 项、M2 16 项、M4 18 项，合计 42 项全部通过。
- ASan/UBSan：三组测试全部通过，开启 leak detection 和 halt-on-error。
- Valgrind：M4 18 项测试退出码 0，无报告错误。
- ECU-B：VIN 读取、DTC 列表、扩展会话、安全解锁、VIN 写入/读回、TesterPresent 普通/抑制响应全部成功。
- ECU-A：按逻辑地址直达，VIN 和支持 DTC 列表读取成功。
- 真实双向分帧：20 字节 VIN 写请求与 20 字节 VIN 读响应均出现 FF/CF/FC。
- 真实多块流控：30 字节请求依次出现 FF、3 个 CF、第二个 FC、最后一个 CF，最终返回预期的 `7F 99 11`。
- Alive Check：约 5.08 s 不活动后收到 `0x0007`，回复 `0x0008` 后连接和诊断继续正常。
- 未知目标 `0x0003`：收到 diagnostic NACK `0x8003`，NACK code `0x03`。
- 断链注入：停止 ECU-B 后无伪造 UDS 响应，网关清理超时路由；重启后在同一 DoIP 连接上重试成功。本次恢复请求从发送到收到响应约 53 ms，这只是单次联调观测，不是性能基准。

典型 VIN 读响应的 CAN 数据（去掉 Linux cooked capture 头）：

```text
0x7E0  03 22 F1 90 00 00 00 00              # SF：ReadDataByIdentifier
0x7E8  10 14 62 F1 90 4C 53 56              # FF：20 字节响应
0x7E0  30 03 01 00 00 00 00 00              # FC：CTS，BS=3，STmin=1 ms
0x7E8  21 41 55 32 31 38 30 4E              # CF #1
0x7E8  22 32 30 30 30 30 30 32              # CF #2
```

## 9. 规范核对入口

- AUTOSAR CP R24-11, Specification of Diagnostic over IP（通用头、路由激活、Alive Check、诊断报文与 ACK/NACK 布局）：
  https://www.autosar.org/fileadmin/standards/R24-11/CP/AUTOSAR_CP_SWS_DiagnosticOverIP.pdf
- Linux Kernel ISO 15765-2 文档（寻址、分帧/流控、STmin、SocketCAN 行为）：
  https://www.kernel.org/doc/html/v6.13/networking/iso15765-2.html
- ISO 15765-2 标准样本（PCI、CAN_DL 与传输层定义）：
  https://cdn.standards.iteh.ai/samples/84211/1cd6b635224b4c64954ed8578fda0bf7/ISO-15765-2.pdf
