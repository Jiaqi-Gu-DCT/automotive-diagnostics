# Automotive Diagnostics

基于 **C++17 / Linux** 的车载 **DoIP / ISO-TP 诊断网关与 ECU 固件下载仿真项目**。

项目通过真实 TCP socket 和 Linux 内核 `vcan0`，连接诊断仪、DoIP 网关、网关内 ECU-A 与 CAN 侧 ECU-B，实现异步网络底座、UDS 核心服务、ISO-TP 分帧与流控，以及带持久化和断点恢复的模拟 Flash 下载。

ECU 和 Flash 均由软件模拟，CAN 通信运行在 Linux `vcan0` 上，可用于协议学习、联调和异常场景复现。

## 目录

- [主要特性](#主要特性)
- [总体架构](#总体架构)
- [模块组成](#模块组成)
- [构建与测试](#构建与测试)
- [快速运行](#快速运行)
- [诊断仪命令](#诊断仪命令)
- [固件下载与断点恢复](#固件下载与断点恢复)
- [协议范围与项目自定义内容](#协议范围与项目自定义内容)
- [测试与质量检查](#测试与质量检查)
- [项目结构](#项目结构)

## 主要特性

### 异步网络底座

- 基于 `epoll LT + eventfd` 的单 Reactor EventLoop。
- 非阻塞 TCP/UDP socket、监听与连接管理。
- 接收 Buffer、输出队列、短写和 `EAGAIN` 处理。
- 一次性/周期定时器、跨线程任务投递与安全停止。
- TCP 字节流半包、粘包处理由上层 Decoder 完成。

### UDS 诊断核心

- `0x10` DiagnosticSessionControl：默认、扩展、编程会话，S3 超时退回默认会话。
- `0x27` SecurityAccess：Seed & Key 演示流程、失败计数和锁定时间。
- `0x22 / 0x2E` ReadDataByIdentifier / WriteDataByIdentifier：VIN、软件版本和自定义下载状态 DID。
- `0x19 / 0x14` ReadDTCInformation / ClearDiagnosticInformation：DTC 查询、清除和文件持久化。
- `0x3E` TesterPresent：支持正响应抑制位。
- 常用 NRC、P2/P2* 和 `0x78 ResponsePending` 处理。
- UDS 核心与传输方式解耦，同一 `UdsServer` 接入私有 TCP 直连、DoIP 本地 ECU 和 ISO-TP CAN ECU。

### DoIP 网关与 ISO-TP

- DoIP/TCP 路由激活、Alive Check、Diagnostic ACK/NACK。
- 按逻辑地址路由到网关内 ECU-A 或 CAN 侧 ECU-B。
- DoIP 网络 EventLoop 与 CAN EventLoop 双线程协作，跨线程交互通过 `runInLoop()` 投递。
- 经典 CAN 普通物理寻址下的 ISO-TP SF、FF、CF、FC。
- BS、STmin、CF 序号回绕、N_Bs/N_Cr 超时和异常链路清理。
- 基于 Linux `CAN_RAW` 的非阻塞 SocketCAN 收发与真实 `vcan0` 三进程联调。

### 模拟 Flash 与断点恢复

- `0x34 / 0x36 / 0x37` RequestDownload、TransferData、RequestTransferExit。
- 块序号检查、`0xFF → 0x00` 回绕和上一块原样重发的幂等确认。
- CRC32 完整性检查、暂存镜像、状态持久化和有效镜像原子替换。
- ECU 进程重启后，诊断仪通过自定义状态 DID 协商已确认偏移并续传。
- 新镜像校验失败时保留旧有效固件。
- 同一刷写核心支持 M2 直连、DoIP 直达 ECU-A 和 DoIP → ISO-TP → ECU-B。

## 总体架构

```text
                           M4：DoIP / CAN 网关模式

m4_tester                   m4_gateway                         m4_can_ecu
┌──────────────────┐        ┌──────────────────────────┐        ┌──────────────────┐
│ TesterShell      │        │ 网络线程 EventLoop        │        │ EventLoop        │
│ DownloadClient   │ DoIP   │  ├─ TCP / DoIP Decoder   │        │ isotp::Endpoint  │
│ doip::Client     │ TCP    │  ├─ 路由激活 / Alive     │        │ uds::UdsServer   │
│ EventLoop        ├───────►│  ├─ ACK / NACK / 路由    │        │ DidStore         │
└──────────────────┘ 13400  │  └─ ECU-A UdsServer      │        │ DtcStore         │
                            │                          │        │ FlashMemory      │
                            │ CAN 工作线程 EventLoop    │        └────────▲─────────┘
                            │  └─ isotp::Endpoint      │                 │
                            └────────────┬─────────────┘                 │
                                         │ ISO-TP / SocketCAN           │
                                         │ CAN ID 0x7E0 / 0x7E8         │
                                         └────────── vcan0 ─────────────┘

目标 0x0001：网关进程内直接调用 ECU-A 的 UdsServer，不经过 CAN。
目标 0x0002：网关通过 CanWorker、ISO-TP 和 vcan0 转发给独立 ECU-B 进程。
```

M2 直连模式不使用 DoIP：

```text
m2_tester ── 4 字节大端长度 + UDS / TCP ──► m2_ecu ──► UdsServer
```

### 地址与示例配置

| 对象 | 地址或参数 |
|---|---|
| 诊断仪逻辑地址 | `0x0E80`，配置文件中为十进制 `3712` |
| 网关逻辑地址 | `0x0000` |
| ECU-A | `0x0001` |
| ECU-B | `0x0002` |
| 网关 → ECU-B CAN ID | `0x7E0` |
| ECU-B → 网关 CAN ID | `0x7E8` |
| DoIP TCP 端口 | 默认 `13400` |
| DoIP 通用头版本 | `0x02`，反码 `0xFD` |
| ISO-TP 寻址 | 经典 CAN、11 位标准 ID、普通物理寻址 |
| 示例 BS / STmin | `3` / `1 ms` |
| 最大 UDS payload | `4095` 字节 |

## 模块组成

| 模块 | 主要内容 | 关键目录 |
|---|---|---|
| M1 | EventLoop、非阻塞 TCP/UDP、Buffer、定时器、跨线程任务 | `include/diagnet/`、`src/` |
| M2 | UDS 会话、安全访问、DID、DTC、NRC、持久化、直连客户端/服务端 | `include/uds/`、`src/uds/` |
| M3 | 模拟 Flash、固件下载、CRC32、原子提交、断点协商与恢复 | `flash.*`、`download_client.*` |
| M4 | DoIP 客户端/网关、双线程转发、ISO-TP、SocketCAN | `include/doip/`、`include/isotp/` |

## 构建与测试

### 环境要求

- Linux，已在 Ubuntu 环境联调。
- 支持 C++17 的编译器。
- CMake `3.16` 或更高版本。
- GoogleTest。
- `iproute2`；`can-utils` 可用于 `candump` 抓帧。
- Python 3，用于断点恢复脚本中的独立 CRC 和逐字节验收。

Ubuntu/Debian 可安装：

```bash
sudo apt update
sudo apt install -y build-essential cmake libgtest-dev iproute2 can-utils python3
```

### 构建

在项目根目录执行：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j2
```

运行测试：

```bash
cd build
ctest --output-on-failure
cd ..
```

可选 CMake 配置：

| 选项 | 默认值 | 作用 |
|---|---:|---|
| `DIAGNET_BUILD_TESTS` | `ON` | 构建单元与集成测试 |
| `DIAGNET_BUILD_EXAMPLES` | `ON` | 构建 M1/M2/M4 示例程序 |
| `DIAGNET_ENABLE_SANITIZERS` | `OFF` | 开启 ASan/UBSan |

## 快速运行

### 1. M2：UDS 直连虚拟 ECU

终端一：

```bash
./build/m2_ecu config/m2_ecu.ini
```

终端二：

```bash
./build/m2_tester 127.0.0.1 13400 \
  'session extended' \
  unlock \
  'write F190 LSVAU2180N2000002' \
  'read F190' \
  'dtc list' \
  'tester present' \
  'tester quiet'
```

### 2. M4：DoIP → Gateway → ISO-TP/vcan → ECU-B

先创建并启用 `vcan0`：

```bash
./scripts/setup_vcan.sh
```

分别打开三个终端：

```bash
# 终端一：CAN 侧 ECU-B
./build/m4_can_ecu config/m4_can_ecu.ini
```

```bash
# 终端二：DoIP 网关，同时承载 ECU-A
./build/m4_gateway config/m4_gateway.ini
```

```bash
# 终端三：诊断 ECU-B
./build/m4_tester 127.0.0.1 13400 0002 \
  'read F190' \
  'dtc list' \
  'session extended' \
  unlock \
  'write F190 LSVAU2180N2000002' \
  'read F190'
```

诊断网关内 ECU-A：

```bash
./build/m4_tester 127.0.0.1 13400 0001 \
  'read F190' \
  'dtc supported'
```

网关和 ECU-B 已启动时，也可以执行：

```bash
./scripts/m4_smoke.sh
```

> M2 与 M4 示例配置默认都使用 TCP `13400`。同时运行时应修改其中一个配置文件的端口，避免 bind 冲突。

### 3. M3：自动复现 ECU-B 重启后的断点续传

停止前面手动启动的 `m4_gateway` 和 `m4_can_ecu`，避免相同 vcan/CAN ID 的示例互相干扰，然后执行：

```bash
./scripts/m3_resume_demo.sh
```

脚本会：

1. 使用独立目录 `runtime/m3-demo/` 和 TCP 端口 `13402`。
2. 生成 900 字节测试镜像。
3. 进入扩展会话、安全解锁并切换至编程会话。
4. 在第一个 254 字节固件块确认后暂停。
5. 关闭并重新启动 ECU-B。
6. 从 ECU 已确认偏移 254 继续下载并提交。
7. 使用 Python `zlib.crc32` 和逐字节比较独立验收 `firmware.bin`。

成功时输出：

```text
INDEPENDENT_VERIFY=PASS ...
M3_RESUME_DEMO=PASS
```

## 诊断仪命令

`m4_tester` 支持交互模式和参数脚本模式：

| 命令 | 作用 |
|---|---|
| `target 0001\|0002` | 切换 ECU-A / ECU-B |
| `session default\|extended\|programming` | 切换诊断会话 |
| `unlock` | 请求 Seed 并提交演示 Key |
| `read F190 [F195 ...]` | 读取一个或多个 DID |
| `write F190 <17-char-VIN>` | 写入 VIN |
| `write <DID> hex:<bytes>` | 写入原始 DID 数据 |
| `dtc count\|list\|supported [mask]` | 查询 DTC |
| `dtc clear [FFFFFF]` | 清除指定 DTC 组或全部 DTC |
| `tester present\|quiet` | 发送普通或抑制正响应的 TesterPresent |
| `keepalive <milliseconds>` | 周期发送 `3E 80` |
| `download <file> <address-hex> [stop-after=N] [bad-crc]` | 下载或续传固件 |
| `flash status` | 通过 DID `0xF1A0` 读取 ECU 下载断点 |
| `flash abort` | 发送 `37 FF`，丢弃暂存下载并保留旧固件 |
| `sleep <milliseconds>` | 脚本延迟 |
| `raw 22 F1 90` | 发送原始 UDS 字节 |

手工下载示例：

```bash
./build/m4_tester 127.0.0.1 13400 0002 \
  'session extended' \
  unlock \
  'session programming' \
  'download /absolute/path/to/firmware.bin 00010000' \
  'flash status'
```

## 固件下载与断点恢复

### 正常流程

```text
诊断仪                                             ECU
   │                                                │
   │ 22 F1 A0：读取下载状态                          │
   │───────────────────────────────────────────────►│
   │                                                │
   │ 34 00 44 <address:4> <totalSize:4>             │
   │───────────────────────────────────────────────►│
   │ 74 20 01 00：maxNumberOfBlockLength=256        │
   │◄───────────────────────────────────────────────│
   │                                                │
   │ 36 <blockCounter> <firmware data>              │
   │───────────────────────────────────────────────►│
   │ 76 <blockCounter>                              │
   │◄───────────────────────────────────────────────│
   │                    ……                          │
   │                                                │
   │ 37 <payloadCRC32:4>                            │
   │───────────────────────────────────────────────►│
   │ 77                                             │
   │◄───────────────────────────────────────────────│
```

默认 `maxNumberOfBlockLength=256` 包含 `0x36` SID 和块序号，因此单个应用块中的固件数据量为：

$$
B_{\mathrm{payload}} = B_{\mathrm{block}} - 2 = 256 - 2 = 254
$$

例如 600 字节镜像需要：

$$
N_{\mathrm{blocks}} = \left\lceil\frac{600}{254}\right\rceil = 3
$$

| 应用块 | 固件区间 | 块内固件长度 | 完成后 ECU 已确认偏移 |
|---|---|---:|---:|
| `36 01` | `[0, 254)` | 254 | 254 |
| `36 02` | `[254, 508)` | 254 | 508 |
| `36 03` | `[508, 600)` | 92 | 600 |

UDS 应用块与 ISO-TP CAN 帧是两层概念。一个 256 字节的 `0x36` 请求在经典 CAN 上仍需通过 FF/CF 分帧，并由 FC 控制传输。

### ECU 与诊断仪何时推进进度

```text
ECU：写入并持久化新块
  → 推进 receivedSize / nextBlockCounter
  → 返回 0x76

诊断仪：收到与当前在途块匹配的 0x76
  → 推进 nextOffset_ / nextBlockCounter_
  → 生成下一块
```

因此 `0x76` 丢失时，ECU 的确认进度可能领先诊断仪。ECU 支持对上一块的原样重发进行内容比较和幂等确认，但当前 `m4_tester` 没有实现超时后的自动重发策略。

### 三个持久化文件

默认位于各 ECU 的 `runtime/<ecu>/flash/`：

| 文件 | 作用 |
|---|---|
| `download.image` | 暂存原始固件数据；`0x34` 时按总长度预分配 |
| `download.state` | 保存已确认偏移、块序号、前缀 CRC 和重复块恢复信息 |
| `firmware.bin` | CRC 校验通过后原子提交的有效固件容器 |

新块采用以下确认顺序：

```text
pwrite(download.image)
  → fsync(download.image)
  → 原子更新 download.state
  → 更新内存状态
  → 返回 0x76
```

这保证元数据中的确认偏移不会领先于已落盘数据。`download.image` 的文件大小只是预分配大小，不能作为已接收进度。

### 重启续传

1. ECU 重启时，`FlashMemory::load()` 验证状态文件和已接收前缀。
2. 新诊断仪通过 DID `0xF1A0` 获取 ECU 断点。
3. `DownloadClient::start()` 核对地址、总长度、阶段、块序号和本地前缀 CRC。
4. 核对一致后，采用 ECU 的确认偏移与下一块序号。
5. 再次发送相同地址和大小的 `0x34`，ECU 保留现有进度。
6. 从未确认偏移继续发送 `0x36`，最后执行 `0x37`。

如果本地镜像前缀与 ECU 不一致，诊断仪拒绝拼接，并提示先执行 `flash abort`。

### DoIP ACK 不等于 UDS 执行成功

DoIP Positive ACK `0x8002` 只表示网关已接受诊断消息。对于 ECU-B，它甚至可能只表示转发任务已投递到 CAN 线程。

```text
DoIP Positive ACK
  ≠ ECU 已收完整条 UDS
  ≠ Flash 已写盘
  ≠ UDS 正响应
```

真正的服务结果由后续独立的 DoIP Diagnostic Message `0x8001` 携带，例如 `62`、`76`、`77` 或 `7F <SID> <NRC>`。

## 协议范围与项目自定义内容

### 已实现的 UDS 服务

| SID | 服务 | 正响应 SID | 说明 |
|---:|---|---:|---|
| `0x10` | DiagnosticSessionControl | `0x50` | 会话切换、P2/P2*、S3 |
| `0x27` | SecurityAccess | `0x67` | 演示 Seed & Key |
| `0x22` | ReadDataByIdentifier | `0x62` | DID 读取 |
| `0x2E` | WriteDataByIdentifier | `0x6E` | DID 写入与持久化 |
| `0x19` | ReadDTCInformation | `0x59` | 数量、列表、支持项查询 |
| `0x14` | ClearDiagnosticInformation | `0x54` | DTC 清除 |
| `0x3E` | TesterPresent | `0x7E` | 支持抑制正响应 |
| `0x34` | RequestDownload | `0x74` | 仅编程会话 |
| `0x36` | TransferData | `0x76` | 仅编程会话 |
| `0x37` | RequestTransferExit | `0x77` | 仅编程会话 |

### 项目自定义 profile

以下内容不是 ISO 14229 对所有实现统一规定的格式：

1. M2 直连使用 `4 字节大端长度 + UDS` 的私有 TCP 分帧。
2. 正常 `0x37` 携带 4 字节大端 CRC32：

   ```text
   37 <crc32[31:24]> <crc32[23:16]> <crc32[15:8]> <crc32[7:0]>
   ```

3. `37 FF` 表示主动中止暂存下载。
4. DID `0xF1A0` 返回自定义 19 字节下载状态：

   | 字段 | 长度 |
   |---|---:|
   | 阶段：Idle=0、Receiving=1、ReadyToExit=2 | 1 |
   | 下载起始地址 | 4 |
   | 固件总长度 | 4 |
   | ECU 已确认字节数 | 4 |
   | 下一块序号 | 1 |
   | 上一块序号 | 1 |
   | 已接收前缀 CRC32 | 4 |

5. 有效固件使用自定义 `M3FW` 容器：

   ```text
   "M3FW" | address:u32be | size:u32be | payload_crc32:u32be
          | payload[size] | container_crc32:u32be
   ```

6. DoIP 客户端在 P2/P2* 外增加 `1500 ms` 的项目传输余量，用于覆盖 DoIP 转发、ISO-TP 分帧/流控和 Flash 写盘；该数值不是 ISO 统一常量，也不是性能指标。

## 测试与质量检查

当前测试源码包含 **51 个 GTest 用例**，CTest 分为 4 组：

| CTest 目标 | 覆盖范围 | 用例数 |
|---|---|---:|
| `diagnet_tests` | Buffer、Config、EventLoop、TCP 网络 | 8 |
| `uds_tests` | UDS 核心、持久化、直连网络 | 16 |
| `m4_tests` | DoIP 协议、DoIP Client、ISO-TP | 19 |
| `m3_tests` | Flash 下载、恢复、重复块和 CRC 异常 | 8 |

2026-12-08 在当前 Ubuntu 项目的 `build` 目录实际执行 CTest，结果为 **4/4 组通过**。

### ASan / UBSan

```bash
cmake -S . -B build-asan \
  -DCMAKE_BUILD_TYPE=Debug \
  -DDIAGNET_ENABLE_SANITIZERS=ON
cmake --build build-asan -j2
cd build-asan
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 \
UBSAN_OPTIONS=halt_on_error=1 \
ctest --output-on-failure
cd ..
```

### 观察真实报文

```bash
# CAN / ISO-TP
candump -td -x vcan0

# 或使用 tcpdump；vcan 抓包可能同时显示 outgoing/incoming 记录
sudo tcpdump -i vcan0 -nn -vv -XX
```

DoIP/TCP 报文可使用 Wireshark 观察。项目中的私有 M2 TCP 分帧、DID `0xF1A0`、`0x37 CRC32` 和 `M3FW` 容器需要按照上述自定义 profile 解释。

## 项目结构

```text
automotive-diagnostics/
├── CMakeLists.txt
├── config/                    # M1/M2/M4 示例配置
├── examples/
│   ├── tcp_echo_server.cpp    # M1 TCP 示例
│   ├── tcp_echo_client.cpp
│   ├── udp_echo.cpp           # M1 UDP 示例
│   ├── m2_ecu.cpp             # M2 直连 ECU，接入 Flash
│   ├── m2_tester.cpp
│   ├── m4_gateway.cpp         # DoIP 网关与 ECU-A
│   ├── m4_can_ecu.cpp         # ISO-TP/CAN 侧 ECU-B
│   └── m4_tester.cpp          # DoIP CLI 与异步下载调度
├── include/
│   ├── diagnet/               # EventLoop、TCP/UDP、Buffer 等
│   ├── uds/                   # UDS、存储、Flash、DownloadClient
│   ├── isotp/                 # ISO-TP 编解码、状态机、SocketCAN
│   └── doip/                  # DoIP 协议、Client、Gateway、CanWorker
├── src/                       # 对应实现
├── scripts/
│   ├── setup_vcan.sh          # 创建并启用 vcan0
│   ├── m4_smoke.sh            # M4 基本联调
│   └── m3_resume_demo.sh      # 中断、ECU-B 重启、续传与独立验收
└── tests/                     # 51 个 GTest 用例
```

构建产物、运行状态、日志和抓包文件由 `.gitignore` 排除。
