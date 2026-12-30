# Network I/O

> 提供异步网络操作基础设施：io_context 事件循环、协程异步读写函数及可取消操作支持。

**import**: `import cnetmod.io;` + `import cnetmod.executor;`
**源码**: `src/io/io_context.cppm`, `src/io/io_operation.cppm`, `src/executor/async_op.cppm`

## 场景导航
- 我要创建并运行事件循环 → [看这里](#场景创建事件循环)
- 我要异步接受 TCP 连接 → [看这里](#场景async_accept)
- 我要异步发起 TCP 连接 → [看这里](#场景async_connect)
- 我要异步读写 TCP 数据 → [看这里](#场景async_read--async_write)
- 我要按分隔符读取数据 → [看这里](#场景async_read_until)
- 我要发送/接收 UDP 数据报 → [看这里](#场景async_recvfrom--async_sendto)
- 我要取消进行中的异步操作 → [看这里](#场景取消操作)
- 我要在事件循环线程执行协程 → [看这里](#场景post_awaitable)

## API 参考

### `io_context`
**签名**: `export class io_context`

I/O 执行上下文抽象基类，封装平台特定 I/O 多路复用机制（IOCP/io_uring/epoll/kqueue）。不可拷贝、不可移动。

| 方法 | 签名 | 说明 |
|------|------|------|
| `run` | `virtual void run() = 0` | 阻塞运行事件循环直到停止 |
| `run_one` | `virtual auto run_one() -> std::size_t = 0` | 运行一次事件循环，返回处理事件数 |
| `poll` | `virtual auto poll() -> std::size_t = 0` | 非阻塞轮询就绪事件 |
| `stop` | `virtual void stop() = 0` | 停止事件循环 |
| `stopped` | `virtual auto stopped() const noexcept -> bool = 0` | 是否已停止 |
| `restart` | `virtual void restart() = 0` | 重置上下文（停止后可重新运行） |
| `post` (协程) | `void post(std::coroutine_handle<> h)` | 投递协程到事件循环（线程安全，无锁） |
| `post` (回调) | `void post(void (*fn)(void*), void* arg, void (*cleanup)(void*) = nullptr)` | 投递回调（零协程开销） |

### `make_io_context`
**签名**: `export auto make_io_context() -> std::unique_ptr<io_context>`

创建平台默认的 io_context 实例。

Linux `io_uring` 后端默认启用内核支持时的
`IORING_SETUP_COOP_TASKRUN`，并将同一事件循环轮次内产生的 SQE 以最多 16 个为一批
提交，减少短小网络操作产生的 `io_uring_enter`。事件循环在等待 CQE 前总会刷新剩余
SQE，因此不会为了凑满批次而无限等待。可用
`CNETMOD_IOURING_COOP_TASKRUN=0` 禁用 cooperative task running，或用
`CNETMOD_IOURING_SUBMIT_BATCH=1..128` 覆盖批量大小；这些是诊断和平台调优开关，
应用通常不应设置。旧内核不接受 cooperative task running 时会自动回退，不影响启动。
ring-fd 注册是否编译和生效必须按构建检查，不能当作默认性能收益。本地 liburing 2.15
把 `IORING_REGISTER_RING_FDS` 声明为枚举，现有 `#ifdef` 因此未编译该路径；该构建下
`CNETMOD_IOURING_REGISTER_RING_FD` 不会改变行为。需要启用的构建必须核对实际 setup
flags、注册结果和线程归属，应用业务不应依赖这个诊断配置。

显式设置 `CNETMOD_IOURING_SQPOLL=1` 可选择 SQPOLL；默认关闭。每个已初始化的
事件循环使用自己的 poller（空闲 20 ms 后休眠），控制循环也可能初始化 ring，因此
poller 数量不能简单等同于 HTTP worker 数量。初始化失败会报错，不静默切回其他模式。
SQPOLL 不与 COOP_TASKRUN/DEFER_TASKRUN 混用；完成回调仍由原事件循环分发，不由
内核 poller 恢复业务协程。不要把多循环全部挂到单个全局 poller 后声称吞吐可随核数增长。

Application 可以按连接负载选用启动配置。HTTP/1.1 短连接及连接频繁建立和关闭的
RPC 使用普通 io_uring，并沿用内核支持时的 COOP_TASKRUN、SINGLE_ISSUER 和
DEFER_TASKRUN 路径及批量提交。

```yaml
application:
  io_profile: short_connections
  io_queue_depth: 256
```

需要评估低延迟长连接时，可以显式启用 SQPOLL。连接池、内部服务和长连接协议应按
实际负载比较尾延迟及 CPU 开销。此配置只选择提交模式。HTTP 的 provided buffer ring
用于 multishot recv，与 Fixed Buffers 是两套接口。当前通用 socket 路径未使用
Fixed Files 或 Fixed Buffers。

```yaml
application:
  io_profile: long_connections
  sqpoll_idle_ms: 20
  io_queue_depth: 256
```

也可以直接配置 `sqpoll: true` 或 `sqpoll: false`。同一配置文件只选
`io_profile` 或 `sqpoll` 其中一个。省略两者时默认使用普通后端。

这些配置改变 ring 的创建参数，变更会返回 `restart_required`。重载不会直接改动已有
socket 所属的 ring。`make_io_context(io_context_options)` 和 `server_context` 的
options 参数使用显式配置；无参或未传 options 的旧入口保留诊断环境变量的行为。
参数范围为 queue_depth 2～32768、sqpoll_idle_ms 1～60000。非 io_uring 后端拒绝
开启 SQPOLL。应用不得通过进程级 setenv 去切换各事件循环。

该模式下 `io_uring_sq_ready()` 包含已发布但内核未消费的条目，不能用作“尚待发布”的
计数。`prepare_sqe()` 遇到满 SQ 时先发布条目，再通过 liburing 的 SQ-space wait
等待 poller 消费，不能将暂时的队列压力当成 socket 读取失败。这个等待发生在后端，
会占住事件循环线程直至 SQ 腾出空间；它不是等待网络请求完成，也不保证更低尾延迟。
`get_sqe()` 仍为不等待的底层接口，获取的条目必须显式提交。两种接口不可混淆。

SQPOLL 的性能必须在相同 CPU 配额下单独验证。按线程统计时，先确认 poller 是否已经
包含在服务端 task group 中；本地 WSL 内核会包含它们，不可漏算，也不可再加一次。
报告需要同时包含默认模式与 SQPOLL 模式的 4/8/16 worker 对照、CPU/请求、尾延迟和
错误计数；通过功能测试不等于通过性能门禁。开启它不构成性能收益承诺。

支持 provided buffer ring 与 multishot recv 时，底层通过
`shared_io_uring_recv_service(io_uring_context&)` 为每个事件循环持有一份共享接收服务。
HTTP 与 WebSocket 等协议应从这里创建轻量 receiver，不得各自注册 buffer ring，也不得
为每条连接创建接收服务。receiver 必须在销毁前 `co_await async_stop()`；完整的内核
provided buffer 应直接解析，只有跨 buffer 的残帧可以复制到协议 carry 缓冲。
`async_stop()` 是接收操作的完成边界：即使 SQ 已满，也必须保留取消请求，等待取消
确认和接收操作的 terminal CQE 后才能销毁 receiver。实现应复用
`io_uring_context::enqueue_cancel()`，禁止因暂时没有 SQE 就返回并释放内核仍引用的
操作状态。`stop()`/关闭 socket 本身不能替代这个等待。
`async_stop()` 保持 task 的延迟执行：创建任务时 receiver 可能尚未开始接收，必须在
等待任务时判断状态。拆分停止协程或合并协议清理边界，不能只凭较小的帧就采用；必须
通过 4/8/16 线程下短连接、持久连接和流水线的关联门禁。重置 receiver 或把 socket
移交给升级协议之前，仍须等待接收结束，异常路径也不能绕过这个边界。


### `post_awaitable`
**签名**: `export struct post_awaitable`

```cpp
co_await post_awaitable{ctx};
// 当前协程切换到 io_context 事件循环线程执行
```

### `post_node`
**签名**: `export struct post_node`

底层投递队列节点，支持两种模式：
1. 协程模式：`coroutine` 字段
2. 回调模式：`callback(callback_arg)` 函数指针

| 字段 | 类型 | 说明 |
|------|------|------|
| `coroutine` | `std::coroutine_handle<>` | 协程句柄 |
| `callback` | `void (*)(void*)` | 回调函数 |
| `callback_arg` | `void*` | 回调参数 |
| `callback_cleanup` | `void (*)(void*)` | 未投递时的清理函数 |
| `heap_owned` | `bool` | 投递后是否自动 delete |

### `io_op_type` 枚举
**签名**: `export enum class io_op_type`

| 值 | 说明 |
|---|------|
| `accept` | 接受连接 |
| `connect` | 发起连接 |
| `read` | 网络读取 |
| `write` | 网络写入 |
| `close` | 关闭 |
| `file_read` | 文件读取 |
| `file_write` | 文件写入 |
| `file_flush` | 文件刷新 |

### `io_result`
**签名**: `export struct io_result`

| 字段 | 类型 | 说明 |
|------|------|------|
| `error` | `std::error_code` | 错误码 |
| `bytes_transferred` | `std::size_t` | 传输字节数 |
| `success` | `auto success() const noexcept -> bool` | 是否成功 |

### 异步网络操作函数

所有异步操作均返回 `task<expected<T, error_code>>`，在协程中使用 `co_await` 调用。每个操作都有可选的 `cancel_token` 取消版本。

#### `async_accept()`
**签名**:
```cpp
export auto async_accept(io_context& ctx, socket& listener)
    -> task<expected<socket, error_code>>;
export auto async_accept(io_context& ctx, socket& listener, cancel_token& token)
    -> task<expected<socket, error_code>>;
```

#### `async_connect()`
**签名**:
```cpp
export auto async_connect(io_context& ctx, socket& sock, const endpoint& ep)
    -> task<expected<void, error_code>>;
export auto async_connect(io_context& ctx, socket& sock, const endpoint& ep,
    cancel_token& token) -> task<expected<void, error_code>>;
```

#### `async_read()` / `async_write()`
**签名**:
```cpp
export auto async_read(io_context& ctx, socket& sock, mutable_buffer buf)
    -> task<expected<size_t, error_code>>;
export auto async_read(io_context& ctx, socket& sock, mutable_buffer buf,
    cancel_token& token) -> task<expected<size_t, error_code>>;

export auto async_write(io_context& ctx, socket& sock, const_buffer buf)
    -> task<expected<size_t, error_code>>;
export auto async_write(io_context& ctx, socket& sock, const_buffer buf,
    cancel_token& token) -> task<expected<size_t, error_code>>;
```

使用 epoll 后端时，`async_read` 和 `async_write` 在所属事件循环中可以立即完成。请保持 socket 和缓冲区有效，直到操作结束。读和写可以同时进行，但同一方向要串行调用。若同方向已有操作挂起，第二次调用会返回 `errc::operation_in_progress`。单次操作可能只传输部分数据，需要完整发送时请用 `async_write_all`。

#### `async_write_all()`
**签名**:
```cpp
export auto async_write_all(io_context& ctx, socket& sock, const_buffer buf)
    -> task<expected<void, error_code>>;
export enum class write_submission : std::uint8_t {
    balanced,
    low_latency
};
export auto async_write_all(io_context& ctx, socket& sock, const_buffer buf,
    write_submission submission) -> task<expected<void, error_code>>;
export auto async_write_all(io_context& ctx, socket& sock, const_buffer buf,
    cancel_token& token) -> task<expected<void, error_code>>;
export auto async_write_gather_all(io_context& ctx, socket& sock,
    std::span<const const_buffer> buffers)
    -> task<expected<void, error_code>>;
```

`write_submission::balanced` 保留事件循环的默认批量提交策略，适合吞吐优先或
流水线写入。`low_latency` 是小型请求/响应写入的后端提示：io_uring 会使用更小的
提交批次，其他后端保持原有行为。不要把它用于大块传输，也不要为了单个协议修改
整个 `io_context` 的全局批量阈值。

`async_write_gather_all` 按顺序写完多个缓冲区。Linux 会先尝试一次非阻塞
scatter/gather 写入；遇到部分写入或临时背压时，从准确偏移继续异步发送。
调用方必须让每个缓冲区的存储持续到协程完成。该重载不接收取消令牌；需要取消
语义时，应使用带 `cancel_token` 的 `async_write_all`。

#### `async_read_until()`
**签名**（字符串分隔符）:
```cpp
export auto async_read_until(io_context& ctx, socket& sock, dynamic_buffer& buf,
    std::string_view delimiter,
    size_t max_bytes = numeric_limits<size_t>::max(),
    size_t read_chunk_size = 4096)
    -> task<expected<size_t, error_code>>;
```
也有 `char delimiter` 版本和 `cancel_token` 版本。返回从缓冲区起始到分隔符的字节数，不消费数据。

#### `async_recvfrom()` / `async_sendto()`
**签名**:
```cpp
export auto async_recvfrom(io_context& ctx, socket& sock,
    mutable_buffer buf, endpoint& peer)
    -> task<expected<size_t, error_code>>;

export auto async_sendto(io_context& ctx, socket& sock,
    const_buffer buf, const endpoint& peer)
    -> task<expected<size_t, error_code>>;
```
均有 `cancel_token` 取消版本。

#### UDP 批量收发与 Linux UDP_GRO

```cpp
export struct udp_received_datagram {
    udp_datagram_buffer bytes;
    endpoint peer;
    std::size_t segment_size{};
};

export auto async_recvfrom_batch(io_context& ctx, socket& sock,
    std::size_t max_datagrams, std::size_t max_datagram_size)
    -> task<expected<std::vector<udp_received_datagram>, error_code>>;
```

Linux io_uring 后端使用 `recvmmsg` 排空一次就绪通知后的数据报。普通接收的 `segment_size == 0`；
当 socket 以 `socket_options{.udp_receive_coalescing = true}` 打开且内核接受 UDP_GRO
时，一个池化接收块可以包含多个相邻 UDP 数据报，`segment_size` 是各段长度，最后一段
可以更短。消费方必须按该字段遍历逻辑数据报，不能把整个缓冲区当成一个协议包。
`max_datagram_size` 仍约束单个逻辑数据报；Linux 后端会为 GRO 物理超包自动使用完整
UDP 接收块，调用方不应为了 GRO 人为放大协议允许的单包上限。

HTTP/3 listener 已内置这种分段处理，并在 Linux io_uring 上自动请求 UDP_GRO；应用使用
`http3_server` 时不需要手动拆包。内核不支持 UDP_GRO 时，socket 自动保留原有
一缓冲区一数据报行为。直接使用批量 UDP API 的协议实现才需要读取 `segment_size`。

## 场景：创建事件循环

```cpp
import std;
import cnetmod.core;
import cnetmod.coro;
import cnetmod.io;
import cnetmod.executor;

namespace cn = cnetmod;

auto run_app(cn::io_context& ctx) -> cn::task<void>
{
    // 应用逻辑...
    ctx.stop();
}

auto main() -> int {
    auto ctx = cn::make_io_context();
    cn::spawn(*ctx, run_app(*ctx));
    ctx->run(); // 阻塞直到 ctx.stop()
    return 0;
}
```

## 场景：async_accept

```cpp
auto accept_loop(cn::io_context& ctx, cn::socket& listener) -> cn::task<void>
{
    for (;;) {
        auto r = co_await cn::async_accept(ctx, listener);
        if (!r) break;
        // *r 是新连接的 socket
        cn::spawn(ctx, handle_client(ctx, std::move(*r)));
    }
}
```

Linux io_uring 后端会让普通和带 `cancel_token` 的 `async_accept()` 共享每个
listener 的 multishot accept 订阅。取消等待会在所属事件循环撤销内核订阅并关闭
尚未交付的已接受描述符；应用仍只需取消 token，不要用关闭或重建 listener 模拟取消。
不支持 multishot 的内核会自动回退到单次 accept。
同一 CQ 批次中的多个 accept 完成会先全部归集，再恢复一次等待协程，避免逐个 CQ
形成递归恢复链；协议层不需要额外排空内核完成队列。

## 场景：async_connect

```cpp
auto sock = *cn::socket::create(cn::address_family::ipv4, cn::socket_type::stream);
auto ep = cn::endpoint{cn::ipv4_address::loopback(), 8080};
auto cr = co_await cn::async_connect(ctx, sock, ep);
if (!cr) { /* 连接失败 */ co_return; }
```

## 场景：async_read / async_write

```cpp
// 读取
std::array<std::byte, 1024> buf{};
auto n = co_await cn::async_read(ctx, sock, cn::buffer(buf));
if (n) std::println("read {} bytes", *n);

// 写入
auto msg = std::string_view{"Hello"};
auto w = co_await cn::async_write(ctx, sock, cn::buffer(msg));
```

## 场景：async_read_until

```cpp
cn::dynamic_buffer dyn;
// 读到 "\r\n" 为止
auto n = co_await cn::async_read_until(ctx, sock, dyn, std::string_view{"\r\n"});
if (n) {
    auto data = dyn.data(); // 包含分隔符的完整行
    dyn.consume(*n);         // 消费已处理的数据
}
```

## 场景：async_recvfrom / async_sendto

```cpp
std::array<std::byte, 1024> buf{};
cn::endpoint peer;
auto n = co_await cn::async_recvfrom(ctx, sock, cn::buffer(buf), peer);
if (n) std::println("from {}: {} bytes", peer.to_string(), *n);

co_await cn::async_sendto(ctx, sock, cn::buffer(std::string_view{"ACK"}), peer);
```

## 场景：取消操作

```cpp
cn::cancel_token token;
// 在另一个协程中取消
token.cancel();
// async_read 会返回 cancelled 错误
auto r = co_await cn::async_read(ctx, sock, buf, token);
```

## 场景：post_awaitable

```cpp
auto worker(cn::io_context& ctx) -> cn::task<void>
{
    // 切换到 io_context 线程执行
    co_await cn::post_awaitable{ctx};
    // 此处代码在事件循环线程运行
}
```

## Do's & Don'ts
| ✅ 正确 | ❌ 错误 |
|---------|---------|
| 用 `make_io_context()` 创建平台默认实例 | 直接 new 具体实现类 |
| 所有 async 函数统一用 `co_await` 调用 | 混用同步/异步操作 |
| 检查返回值 `expected<T, error_code>` | 忽略错误码假设操作成功 |
| 用 `cancel_token` 优雅取消操作 | 直接关闭 socket 来中断等待 |
| `async_read_until` 后调用 `consume` | 忘记消费已处理的数据导致内存增长 |
| `async_write_all` 确保全部写完 | 用 `async_write` 假设一次写完 |

## 参考源码
- `src/io/io_context.cppm` — io_context 事件循环、post_awaitable、make_io_context
- `src/io/io_operation.cppm` — io_op_type、io_result、io_operation 基类
- `src/executor/async_op.cppm` — 所有异步网络/文件/串口/定时器操作函数
- `examples/core/echo_server.cpp` — TCP Echo 完整示例
