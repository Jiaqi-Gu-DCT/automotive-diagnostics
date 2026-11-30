# M1 设计说明

## 1. 整体分层

```text
M5  SOME/IP / SOME/IP-SD
M4  DoIP 路由 / ISO-TP / SocketCAN
M3  UDS 刷写链路（0x34/0x36/0x37）
M2  UDS 会话、安全访问、DTC、NRC
------------------------------------------------
M1  TCP / UDP / Timer / Buffer / Logger / Config
```

网络层只负责字节传输，不负责诊断语义。M2 将基于 `Buffer` 解析完整 UDS PDU；M4 的 DoIP 使用 TCP Client/Server，UDP 发现使用 UdpEndpoint；M5 的 SD 组播直接使用 UdpEndpoint 和定时器。

## 2. 线程与事件模型

- 一个 `EventLoop` 属于一个线程，socket、连接表和缓冲区只在该线程修改。
- 其他线程调用 `TcpConnection::send()`、`forceClose()` 时，通过 `runInLoop()` 投递任务。
- `eventfd` 唤醒阻塞在 `epoll_wait()` 的线程，避免跨线程任务依赖超时轮询。
- 使用 epoll LT。一次 `recv` 未读完时，下一轮仍会收到可读通知，降低 ET 下必须彻底 drain 的复杂度。

## 3. TCP 半包与发送积压

### 接收

TCP 不保留应用报文边界。`handleRead()` 只把字节追加到 `Buffer`，协议回调必须：

1. 检查可读长度是否够协议头；
2. 检查完整 payload 是否到齐；
3. 只 `retrieve()` 已完整消费的部分；
4. 不完整时保留下次继续，不丢弃、不阻塞等待。

### 发送

- 输出队列为空时先尝试直接 `send()`。
- 短写或 EAGAIN 时，把剩余字节追加到输出队列并注册 EPOLLOUT。
- 可写事件到来后继续发送；队列清空后取消 EPOLLOUT，避免可写事件空转。
- 高水位回调用于后续网关实施反压；它不是丢包策略。

### 关闭

- `shutdown()` 等输出队列清空后半关闭写方向。
- `forceClose()` 注销 epoll 事件并触发关闭回调。
- `MSG_NOSIGNAL` 防止对端提前关闭时 SIGPIPE 终止整个 ECU 进程。

## 4. 定时器的后续用途

- UDS：S3 会话超时、P2/P2* 响应超时。
- DoIP：路由激活、车辆发现、诊断连接保活。
- SOME/IP-SD：OfferService 周期、TTL 过期、订阅续期。

## 5. M1 验收标准

- 自动化测试通过，包括 256 KiB TCP 二进制数据回环，覆盖非阻塞写路径。
- UDP 二进制数据报回环一致。
- 周期定时器可取消，跨线程任务可唤醒 epoll。
- 缓冲区能保留部分协议数据并正确压缩已消费空间。
- 编译无错误；不以 echo demo 代替连接生命周期测试。
