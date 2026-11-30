# 车载诊断通信系统（M1：异步网络通信底座）

本项目最终目标是实现一套运行在 Linux 上的车载诊断系统：诊断仪经 DoIP 网关访问以太网 ECU 与虚拟 CAN ECU，完成 UDS 诊断、固件刷写及 SOME/IP 服务发现。

当前仓库只包含 **M1 网络底座**，不冒充已经实现车载协议。后续 M2～M5 均复用本模块。

## M1 已实现

- `EventLoop`：epoll LT 事件循环、eventfd 跨线程唤醒、一次性/周期定时器。
- `TcpConnection`：非阻塞读写、输入缓冲区、输出发送队列、EPOLLOUT 按需注册、半关闭、对端断开处理、高水位回调。
- `TcpServer / TcpClient`：连接建立、连接表管理、关闭回调。
- `UdpEndpoint`：数据报收发、广播开关、组播加入接口（供 SOME/IP-SD 使用）。
- `Buffer`：读/写下标分离、已读数据压缩、按需扩容；允许协议解析器保留不完整报文。
- `Logger / Config`：线程安全分级日志、INI 配置。
- GoogleTest 单元与回环网络测试、TCP/UDP 示例程序。

## 构建与测试

```bash
cd ~/projects/automotive-diagnostics
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j"$(nproc)"
(cd build && ctest --output-on-failure)
```

直接运行测试程序可看到每个用例：

```bash
./build/diagnet_tests
```

## 内存与未定义行为检查

```bash
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DDIAGNET_ENABLE_SANITIZERS=ON
cmake --build build-asan -j"$(nproc)"
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 ./build-asan/diagnet_tests
```

## TCP 示例

终端 1：

```bash
./build/m1_tcp_echo_server config/m1.ini
```

终端 2：

```bash
./build/m1_tcp_echo_client 127.0.0.1 9000 "hello over TCP"
```

也可不指定配置，此时服务端默认监听 `0.0.0.0:9000`。

## UDP 示例

终端 1：

```bash
./build/m1_udp_echo server 0.0.0.0 9001
```

终端 2：

```bash
./build/m1_udp_echo client 127.0.0.1 9001 "hello over UDP"
```

## 工程结构

```text
include/diagnet/   对外头文件
src/               网络底座实现
examples/          M1 TCP/UDP 示例
tests/             单元与回环集成测试
config/            示例配置
docs/              架构与开发说明
```

## 当前边界（有意保留给后续阶段）

- 采用单 Reactor、epoll LT，先保证状态机和关闭路径正确；性能对比与多 Reactor 扩展放到后续优化。
- TCP 示例仅透传字节，不在网络层猜测 UDS/DoIP 帧边界；完整报文解析属于对应协议模块。
- UDP 不实现重传、排序或拥塞控制，这些能力不能由 socket 包装层凭空获得。
- 示例不是压测结果，README 不填写未经实测的 QPS/并发数。

详细设计见 `docs/m1-design.md`。
