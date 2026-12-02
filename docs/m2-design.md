# M2：UDS 诊断服务设计与使用

## 1. 模块目标与边界

M2 在 M1 的单 Reactor 网络底座上实现一个可运行的虚拟 ECU 和诊断仪，而不是把 TCP 收到的字节直接 `switch` 成几个正响应。模块覆盖：

- 诊断会话、安全访问、DID、DTC、TesterPresent 和异常 NRC。
- S3 会话超时、周期保活、P2/P2* 客户端超时，以及 `0x78 ResponsePending`。
- DID/DTC 的 CRC 完整性检查、原子写入和重启恢复。
- TCP 半包、粘包、多帧和非法长度处理。
- 协议核心与传输适配分离，为 M3 刷写和 M4 DoIP 复用。

**当前 TCP 格式是项目内部的直接诊断测试传输，不是 DoIP，也不宣称是标准 UDSonTCP。** M4 才实现 ISO 13400 DoIP。这样划分是为了先独立验证 UDS 状态机，避免把 UDS 与 DoIP 两种协议错误混在一起。

## 2. 分层与数据流

```text
m2_tester / 自动化测试
        |
UdsTcpClient：单 outstanding 请求队列、P2/P2*、响应 SID 校验
        |
DirectTcpFrameDecoder：4 字节大端长度 + UDS payload
        |
M1 TcpClient / TcpServer / TcpConnection / Buffer / EventLoop
        |
UdsTcpServer：每条连接一个 Peer，负责分帧和响应写回
        |
UdsServer：不依赖 socket 的 UDS 应用核心
        |
DidStore / DtcStore：ECU 级数据和持久化
```

`UdsServer::handleRequest()` 输入一条完整 UDS 请求，输出一条响应；抑制正响应时返回空数组。它不知道请求来自直接 TCP、DoIP 还是后续 ISO-TP 路由，因此 M4 不需要复制一套诊断服务逻辑。

### 线程和状态所有权

- 所有网络回调、会话状态和 ECU 数据都在同一个 `EventLoop` 线程中访问，当前不需要锁。
- 每条 TCP 连接拥有独立的 `Session`、`SecurityAccess`、S3 活跃时间和分帧器。
- DID/DTC 属于 ECU，而不是某个测试仪连接，所以由所有 Peer 共享。
- 连接断开后，其 Peer 被销毁；DID/DTC 保留，新连接从默认会话开始。

## 3. 服务与权限矩阵

| 服务 | 当前实现 | 会话/安全策略 |
|---|---|---|
| `0x10 DiagnosticSessionControl` | 默认、扩展、编程会话；返回 P2/P2* | 编程会话只能从已解锁的扩展会话进入 |
| `0x27 SecurityAccess` | `01` 请求 32 位种子，`02` 提交 32 位密钥 | 仅扩展会话；包含顺序检查、失败计数和锁定 |
| `0x22 ReadDataByIdentifier` | 单个或多个 DID | 默认、扩展、编程会话可读 |
| `0x2E WriteDataByIdentifier` | 写入可写 DID | 扩展会话且已解锁 |
| `0x19 ReadDTCInformation` | `01` 数量、`02` 按状态掩码、`0A` 支持列表 | 默认和扩展会话 |
| `0x14 ClearDiagnosticInformation` | 清除全部 `FFFFFF` 或指定 DTC | 扩展会话且已解锁 |
| `0x3E TesterPresent` | `00` 正响应、`80` 抑制正响应 | 任意会话；刷新 S3 活跃时间 |

DID：

- `F190`：17 字节 VIN，可写；校验长度、字符集并排除 `I/O/Q`。
- `F195`：软件版本，只读。

安全算法是可复现的教学算法，代码和诊断仪都能计算，**不能当作量产 ECU 安全方案**。量产项目应由 OEM 算法、HSM 或安全固件替代。失败计数和锁定时间不会因为切换会话而被清零，避免用会话切换绕过延迟。

S3 默认 5000 ms。任何有效诊断请求都会刷新活跃时间；超时后退回默认会话并复位安全状态。诊断仪的 `keepalive` 使用周期 `3E 80` 保活。

## 4. 直接 TCP 分帧与客户端时序

每条线上的报文为：

```text
0               4               4 + N
+---------------+---------------+
| uint32_be N   | N 字节 UDS    |
+---------------+---------------+
```

- 最大 UDS payload 为 4095 字节；空帧和超大帧关闭连接。
- 半包保留在 M1 `Buffer` 中；一次读取可解出多帧。
- 诊断仪最多一个等待响应的请求，其余排队，防止响应与请求错配。
- 正响应 SID 必须等于请求 SID + `0x40`；负响应必须携带原请求 SID。
- `0x50` 响应更新客户端 P2/P2*；其中 P2* 的线上单位是 10 ms。
- 收到 `7F <SID> 78` 后，不完成请求，而是将超时延长到 P2*。

## 5. 持久化与异常路径

可写 DID 和 DTC 分别存入 `dids.bin`、`dtcs.bin`：

- 文件包含 magic、记录和末尾 CRC32。
- 写入临时文件，`fsync` 后用 `rename` 原子替换目标文件。
- 首次启动没有文件属于正常情况，使用代码中的默认值。
- 文件存在但 CRC/长度损坏时报告错误并保留默认值，不解析不可信记录。
- 写入失败时回滚内存值，避免“客户端收到成功但内存与磁盘状态不一致”。

示例 DTC 只在 **DTC 文件不存在的首次 demo 启动**时播种。执行 `0x14` 后即使重启，也不会因再次播种而复活。

覆盖的异常包括：未知 SID/DID、非法长度、无权限写入、未请求种子就发密钥、错误密钥、连续失败锁定、S3 超时、半包、粘包、超大帧、未连接发送、 非请求对应的响应和持久化 CRC 损坏。

## 6. 构建与运行

在 Ubuntu 项目根目录执行：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DDIAGNET_BUILD_EXAMPLES=ON
cmake --build build -j4
```

终端 1，启动虚拟 ECU：

```bash
./build/m2_ecu config/m2_ecu.ini
```

终端 2，执行完整诊断流程：

```bash
./build/m2_tester 127.0.0.1 13400 \
  'session extended' \
  'unlock' \
  'write F190 LSVAU2180N2000002' \
  'read F190' \
  'dtc count' \
  'dtc list' \
  'dtc clear' \
  'dtc count' \
  'tester present' \
  'tester quiet'
```

不传后续命令时进入交互模式：

```bash
./build/m2_tester 127.0.0.1 13400
```

常用命令：

```text
session default|extended|programming
unlock
read F190 [F195 ...]
write F190 <17-char-VIN>
write <DID> hex:<bytes>
dtc count|list|supported [mask]
dtc clear [FFFFFF]
tester present|quiet
keepalive <milliseconds>
raw 22 F1 90
help
quit
```

例如，默认会话直接写 VIN 应返回 `0x7E`；扩展会话但未解锁时返回 `0x33`；未请求种子直接提交密钥返回 `0x24`。可用 `raw` 构造异常请求验证 NRC。

配置文件为 `config/m2_ecu.ini`，可调整端口、S3、P2/P2*、安全失败次数、锁定时间、VIN 和存储目录。默认运行数据写入 `runtime/ecu0/`，该目录已被 Git 忽略。

## 7. 测试与已执行验收

```bash
./build/uds_tests --gtest_color=no
./build/diagnet_tests --gtest_color=no
cd build && ctest --output-on-failure
```

当前自动化包含 M2 16 项、M1 回归 8 项，覆盖核心服务、异常 NRC、安全锁定、TesterPresent/S3、持久化、半包/粘包、真实 TCP 联调和 ResponsePending/P2*。

sanitizer 构建：

```bash
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug \
  -DDIAGNET_ENABLE_SANITIZERS=ON -DDIAGNET_BUILD_EXAMPLES=ON
cmake --build build-asan -j4
ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 \
UBSAN_OPTIONS=halt_on_error=1 ./build-asan/uds_tests
```

已使用独立 `m2_ecu` 与 `m2_tester` 进程完成：扩展会话、解锁、VIN 写入/读回、DTC 查询/清除、普通/抑制 TesterPresent，以及 ECU 重启后的 VIN 和 DTC 持久化检查。最终 Valgrind 结果为 0 errors、0 leaks，退出时仅剩继承的标准输入/输出/错误描述符。

## 8. 当前限制与后续复用

- M2 不是完整 ISO 14229 一致性认证实现，只实现项目明确列出的服务和项目自定义 ECU 策略。
- DTC 状态位和清除组策略是简化模型，未模拟具体 OEM 的全部状态位迁移和分组表。
- M3 在同一个 `UdsServer` 中增加 `0x34/0x36/0x37` 及刷写状态，复用编程会话入口，不另建 ECU 核心。
- M4 增加标准 DoIP 和 ISO-TP 传输适配，继续调用 `handleRequest()`，不把直接 TCP 帧改名为 DoIP。
- 当前保持用户已确认的单 Reactor；没有实测依据时不引入多 Reactor 和共享状态竞争。
