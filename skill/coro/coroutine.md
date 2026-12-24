# Coroutine 并发原语

> C++20 协程原语集合：task、channel、mutex、semaphore、wait_group、cancel_token；等待路径不阻塞事件循环。

`channel`、`async_mutex`、`async_shared_mutex`、`async_semaphore` 与
`async_wait_group` 支持跨事件循环唤醒：等待节点记录挂起时的
`io_context::current()`，由其他线程/循环完成或释放时，会把 continuation 投递回等待者所属
循环。不要在自定义同步原语里直接对外部循环的 coroutine handle 调用 `resume()`。

## 事件循环恢复契约

- `task<T>`、返回值和异常传播不绑定线程；事件循环归属由所等待的 awaitable 决定。
- cnetmod 自带 socket、timer、文件 I/O 和上述协程同步原语会在其所属/等待者循环恢复。
- `starts_on(loop, task)` 只决定任务从哪个循环开始，不能保证第三方 awaitable 完成后仍在该循环。
- 第三方 awaitable、自定义回调桥或线程池可能从任意线程完成时，必须保存调用处的
  `io_context::current()`，并用 `resume_on(*caller, operation)` 发布返回值或异常。
- HTTP handler、SSE writer、数据库连接和循环本地组件在每次访问前都必须已经回到其 owner loop；
  禁止从外部线程直接 `coroutine_handle::resume()`。

```cpp
auto invoke_on_owner(io_context& owner, task<int> operation)
    -> task<int>
{
    auto* caller = io_context::current();
    if (caller != nullptr && caller != &owner)
        co_return co_await resume_on(*caller,
            starts_on(owner, std::move(operation)));
    co_return co_await std::move(operation);
}
```

Application 的 `offload()` 已自动捕获并返回调用者循环，不要在它外面重复套
`resume_on()`。只有直接使用第三方 awaitable、`pool_post_awaitable` 或自行实现跨线程
完成源时，调用方才负责显式恢复。

**import**: `import cnetmod.coro.task;` / `import cnetmod.coro.channel;` / `import cnetmod.coro.mutex;` 等子模块
**源码**: `src/coro/task.cppm`, `spawn.cppm`, `channel.cppm`, `mutex.cppm`, `shared_mutex.cppm`, `semaphore.cppm`, `wait_group.cppm`, `cancel.cppm`

## 场景导航

- 写异步函数并同步等待 → [`task` + `sync_wait`](#taskt--sync_wait)
- 并发执行多个任务 → [`when_all`](#when_all)
- 启动即发即弃后台任务 → [`spawn`](#spawn)
- 生产者/消费者传递数据 → [`channel`](#channel)
- 保护协程共享数据 → [`async_mutex`](#async_mutex)
- 多读单写 → [`async_shared_mutex`](#async_shared_mutex)
- 限制并发数量 → [`async_semaphore`](#async_semaphore)
- 等待一组协程完成 → [`async_wait_group`](#async_wait_group)
- 取消异步操作 → [`cancel_token`](#cancel_token)

## API 参考

### `task<T>` / `sync_wait`

**签名**:
```cpp
export template <typename T> class task;       // 协程返回类型（不可拷贝，可移动）
export template <typename T> auto sync_wait(task<T> t) -> T;  // 阻塞等待，不驱动 io_context
export void sync_wait(task<void> t);
export template <typename T>
auto resume_on(io_context& target, task<T> operation) -> task<T>;
```

```cpp
import std;
import cnetmod.coro.task;
using namespace cnetmod;

auto compute(int x) -> task<int> { co_return x * x; }

int main() {
    auto r = sync_wait(compute(42));  // r = 1764
    std::println("{}", r);
}
```

`sync_wait()` 只在当前线程恢复协程并等待结果，**不会运行 `io_context`**。
因此它只适用于纯协程计算，或所依赖的事件循环已经在其他线程运行的任务。
如果任务会等待由尚未运行的 `io_context` 完成的网络、定时器或文件 I/O，直接
`sync_wait()` 会永久等待。应用入口应使用 `spawn(ctx, task)` 后调用 `ctx.run()`；
不要用 `sync_wait()` 代替事件循环。

`sync_wait()` 也不是第三方协程库或阻塞 API 的桥接器。接入阻塞函数时使用
`thread_pool`、`spawn_on` 或 `blocking_invoke`；接入其他协程库提供的 awaitable
时使用 `from_awaitable`。若第三方 awaitable 可能在任意线程完成，用
`resume_on(request_io, operation)` 显式保证成功返回和异常处理都回到请求所属的
`io_context`；不要把 Application 控制循环误当成请求循环。执行域切换、返回目标
`io_context` 及生命周期要求见
[Executor 与 Bridge](executor-bridge.md)。

`task<T>` 的协程帧按编译目标选择对齐：普通目标使用 `max_align_t`，启用 AVX 时
使用 32 字节，启用 AVX-512 时使用 64 字节。这不是要求业务对象手工对齐，而是
框架对优化构建的正确性保证：Clang 可能在 `x86-64-v3`/`native` 下对帧内聚合
初始化生成对齐向量写入；与此同时，普通目标不应被迫承担过对齐分配的开销。不要
删除或绕过 promise 的目标感知对齐分配；Release CPU 目标、LTO、mimalloc 开关
组合必须保留真实并发请求测试，不能只验证编译通过。

---

### `task_group` — 有边界的并发 fan-out

`task_group` 为一组子任务建立生命周期边界：每个子任务拿到独立的 `cancel_token`；第一个失败的子任务会取消同组其余任务；`join()` 始终等待全部已启动任务收束。需要由请求整体等待的工作不要改用 detached `spawn()`。

```cpp
cnetmod::task_group group{ctx, cnetmod::deadline::after(std::chrono::seconds{1})};
group.run([&](cnetmod::cancel_token& token)
    -> task<std::expected<void, std::error_code>> {
    co_return co_await refresh_cache(token);
});
group.run([&](cnetmod::cancel_token& token)
    -> task<std::expected<void, std::error_code>> {
    co_return co_await load_profile(token);
});
if (auto done = co_await group.join(); !done)
    co_return std::unexpected(done.error());
```

`cancel()` 表示调用方取消；构造时给出的 `deadline` 到期时取消整组，`join()` 返回 `std::errc::timed_out`。`run()` 在开始 `join()` 后返回 `false`，因此应先提交全部子任务再等待。

### `when_all`

**签名**:
```cpp
export template <typename T1, typename T2>
auto when_all(task<T1>, task<T2>) -> task<std::tuple<T1, T2>>;

export template <typename T1, typename T2, typename T3>
auto when_all(task<T1>, task<T2>, task<T3>) -> task<std::tuple<T1, T2, T3>>;

export template <typename... Ts> requires(sizeof...(Ts) >= 4)
auto when_all(task<Ts>...) -> task<std::tuple<Ts...>>;

// void + 非void 组合：返回非void结果
export template <typename T2> requires(!std::is_void_v<T2>)
auto when_all(task<void>, task<T2>) -> task<T2>;

export auto when_all(task<void>, task<void>) -> task<void>;
```

所有子任务**真正并发**启动（非顺序 await），全部完成后恢复调用者。
即使子任务在启动阶段同步完成、或从不同工作线程恢复，`when_all` 也会先完成
启动/挂起交接再恢复父协程；不会在 `await_suspend()` 尚未返回时销毁组合器状态。

```cpp
auto [a, b] = co_await when_all(fetch_a(), fetch_b());
```

---

### `spawn`

**签名**: `export void spawn(io_context& ctx, task<void> task_to_run);`

即发即弃：投递到 `io_context` 后立即返回。未捕获异常调用 `std::terminate()`。

需要隔离异常时使用 `spawn_guarded(ctx, task, on_error)`，回调接收
`std::exception_ptr`，回调自身异常也被捕获。固定基础设施回调可使用
`spawn_guarded<on_error>(ctx, task)` 编译期绑定，不在协程帧中保存运行时回调。
包装协程开始前的分配失败仍可能抛给调用者。两种 guarded 接口均不是 join 机制，
不能代替关键任务的生命周期监管和取消。普通 `spawn()` 的终止语义保持不变。

---

### `channel<T>`

有界异步通道，环形缓冲 + 自适应自旋锁 + 直接交接优化。

**签名**: `export template <typename T> class channel;`

| 方法 | 签名 | 说明 |
|------|------|------|
| 构造 | `explicit channel(std::size_t capacity = 1)` | 指定缓冲区容量 |
| send | `auto send(T value) -> send_awaitable` | `co_await ch.send(v)` → `bool`（false=已关闭） |
| receive | `auto receive() -> recv_awaitable` | `co_await ch.receive()` → `std::optional<T>` |
| try_send | `auto try_send(T value) -> bool` | 非阻塞发送 |
| try_receive | `auto try_receive() noexcept -> std::optional<T>` | 非阻塞接收 |
| try_receive_many | `auto try_receive_many(std::vector<T>&, std::size_t) -> std::size_t` | 批量接收 |
| close | `void close() noexcept` | 关闭通道，唤醒所有等待者 |
| is_closed | `auto is_closed() const noexcept -> bool` | 查询状态 |

```cpp
import std;
import cnetmod.coro.task;
import cnetmod.coro.channel;
using namespace cnetmod;

auto producer(channel<int>& ch, int n) -> task<void> {
    for (int i = 0; i < n; ++i) co_await ch.send(i);
    ch.close();
}
auto consumer(channel<int>& ch) -> task<void> {
    while (auto val = co_await ch.receive())
        std::println("recv {}", *val);
}
auto run() -> task<void> {
    channel<int> ch(2);
    co_await when_all(producer(ch, 5), consumer(ch));
}
int main() { sync_wait(run()); }
```

---

### `async_mutex`

非阻塞协程互斥锁，竞争时挂起协程而非阻塞线程。

**签名**: `export class async_mutex;`

| 方法 | 签名 | 说明 |
|------|------|------|
| lock | `auto lock() noexcept -> lock_awaitable` | `co_await mtx.lock()` |
| unlock | `void unlock() noexcept` | 释放锁 |
| try_lock | `auto try_lock() noexcept -> bool` | 非阻塞尝试 |

**RAII 守卫** — `export class async_lock_guard;`：
```cpp
co_await mtx.lock();
async_lock_guard guard(mtx, std::adopt_lock);
// ... 临界区 ...（析构自动解锁）
```

---

### `async_shared_mutex`

非阻塞协程读写锁，**写者优先**防止写者饥饿。

**签名**: `export class async_shared_mutex;`

| 方法 | 签名 | 说明 |
|------|------|------|
| lock_shared | `auto lock_shared() noexcept -> lock_shared_awaitable` | 获取共享读锁 |
| unlock_shared | `void unlock_shared() noexcept` | 释放读锁 |
| lock | `auto lock() noexcept -> lock_awaitable` | 获取独占写锁 |
| unlock | `void unlock() noexcept` | 释放写锁 |

**RAII 守卫**: `async_shared_lock_guard`（读）、`async_unique_lock_guard`（写）。

```cpp
async_shared_mutex rw;
co_await rw.lock_shared();
async_shared_lock_guard rg(rw, std::adopt_lock);
// ... 读取 ...

co_await rw.lock();
async_unique_lock_guard wg(rw, std::adopt_lock);
// ... 写入 ...
```

---

### `async_semaphore`

非阻塞协程计数信号量，限制并发数量。

**签名**: `export class async_semaphore;`

| 方法 | 签名 | 说明 |
|------|------|------|
| 构造 | `explicit async_semaphore(std::size_t initial_count) noexcept` | 初始许可数 |
| acquire | `auto acquire() noexcept -> acquire_awaitable` | `co_await sem.acquire()` |
| release | `void release() noexcept` / `void release(std::size_t n) noexcept` | 释放许可 |
| try_acquire | `auto try_acquire() noexcept -> bool` | 非阻塞尝试 |
| available | `auto available() const noexcept -> std::size_t` | 可用许可数 |

---

### `async_wait_group`

类似 Go `sync.WaitGroup`，等待一组协程完成。

**签名**: `export class async_wait_group;`

| 方法 | 签名 | 说明 |
|------|------|------|
| add | `void add(int n = 1) noexcept` | 增加计数 |
| done | `void done() noexcept` | 减少计数，到零唤醒等待者 |
| wait | `auto wait() noexcept -> wait_awaitable` | `co_await wg.wait()` |
| count | `auto count() const noexcept -> int` | 当前计数（仅供监控） |

---

### `cancel_token`

异步操作取消令牌。线程安全，不可拷贝/移动（地址稳定性）。

**签名**: `export class cancel_token;`

| 方法 | 签名 | 说明 |
|------|------|------|
| cancel | `void cancel() noexcept` | 请求取消（多次调用仅首次生效） |
| is_cancelled | `auto is_cancelled() const noexcept -> bool` | 是否已取消 |
| reset | `void reset() noexcept` | 重置以供复用（前提：无进行中操作） |

## Do's & Don'ts

| ✅ 正确 | ❌ 错误 |
|---------|---------|
| 仅对纯计算或已有独立事件循环的任务使用 `sync_wait()` | 用 `sync_wait()` 等待尚未运行的 `io_context` I/O |
| 应用入口使用 `spawn(ctx, task)` + `ctx.run()` | 在协程内部调用 `sync_wait()` |
| 用 `async_lock_guard` RAII 管理锁 | 手动 `unlock()` 忘记异常路径释放 |
| `close()` 后仍可 `receive()` 读取缓冲数据 | 假设 `close()` 后 `receive()` 立即返回 `nullopt` |
| `when_all()` 并发执行独立任务 | 用 `when_all()` 执行有依赖的任务 |
| `cancel_token` 通过 `reset()` 复用 | 拷贝或移动 `cancel_token`（已 delete） |
| `spawn()` 启动不关心结果的后台任务 | 用 `spawn()` 启动需要返回值的任务 |

## 参考示例

- `examples/concurrency/channel_demo.cpp` — channel 生产者/消费者模式
- `examples/concurrency/mutex_demo.cpp` — async_mutex 保护共享状态

## 协程组合子与流式生成器（`cnetmod.coro.combinators` & `cnetmod.coro.generator`）

均已由 `import cnetmod.coro;` 聚合导出，也可单独 `import cnetmod.coro.combinators;` / `import cnetmod.coro.generator;`。

### 组合子与管道语法糖（`cnetmod.coro.combinators`）

```cpp
// 同步入口等待单个协程完成（适合 main/CLI/测试）
auto val = cnetmod::sync_await(*io, my_task());

// 动态批量并发（保序）与有界并发窗口
auto all = co_await cnetmod::when_all_vec(*io, std::move(tasks));
auto bounded = co_await cnetmod::when_all_windowed(*io, std::move(factories), /*max_concurrency=*/8);

// 竞速：返回最快完成项并自动取消其余兄弟任务
auto fastest = co_await cnetmod::race(*io, std::move(factories));

// `|` 管道适配器：超时、截止时间、指数退避重试、链式映射
auto res = co_await (
    fetch_user(id)
    | cnetmod::timeout_after(*io, std::chrono::seconds{2})
    | cnetmod::then([](auto r) { return transform(std::move(r)); })
);
auto retried = co_await (
    [&]() { return call_remote(); }
    | cnetmod::retry_with(*io, cnetmod::retry_options{.max_attempts = 3})
);
```

### 异步流式生成器（`cnetmod.coro.generator`）

```cpp
auto stream_items(cnetmod::io_context& io) -> cnetmod::async_generator<int>
{
    for (int i = 1; i <= 100; ++i)
    {
        co_await cnetmod::async_sleep(io, std::chrono::milliseconds{1});
        co_yield i;
    }
}

// 惰性管道：`take(3)` 满足后立即销毁上游协程帧，停止生产
auto vals = co_await (
    stream_items(*io)
    | cnetmod::filter([](int x) { return x % 2 == 0; })
    | cnetmod::map([](int x) { return x * 10; })
    | cnetmod::take(3)
).collect(); // [20, 40, 60]
```
