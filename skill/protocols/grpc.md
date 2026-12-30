# gRPC

> 基于 HTTP/2 的高性能 gRPC 框架，支持 unary/streaming 调用、protobuf 编解码、健康检查、反射及服务治理。

**import**: `import cnetmod.protocol.grpc;`
**CMake**: `-DCNETMOD_ENABLE_GRPC=ON`
**依赖**: `cnetmod.protocol.http`、`cnetmod.io.io_context`、`cnetmod.coro.task`
**源码**: `src/protocol/grpc/`

## 场景导航

- 我要做 gRPC 服务端 → [看这里](#场景1grpc-服务端)
- 我要做 gRPC 客户端 → [看这里](#场景2grpc-客户端)
- 我要让客户端和服务端边发边收 → [双向交互](#双向交互)
- 我要做认证拦截器 → [看这里](#场景3拦截器)
- 我要做服务治理 → [看这里](#场景4governance-治理)

## 核心类型

**`grpc::status_code`** — 标准 gRPC 状态码：`ok(0)`、`cancelled(1)`、`invalid_argument(3)`、`not_found(5)`、`unavailable(14)`、`unauthenticated(16)` 等 17 种

**`grpc::byte_buffer`** — `std::vector<std::byte>` 类型别名

**`grpc::metadata`** — `std::multimap<std::string, std::string>`，gRPC 请求/响应头

**`grpc::status`** — 调用状态：
```cpp
struct status {
    status_code code; std::string message; metadata trailers;
    auto ok() const noexcept -> bool;
};
```

**`grpc::call_kind`** — 调用类型：`unary`、`client_streaming`、`server_streaming`、`bidi_streaming`

**`grpc::compression_algorithm`** — 压缩算法：`identity`、`gzip`

**`grpc::call_options`** — 调用选项：`headers`、`timeout`、`compression`

**`grpc::call_context`** — 服务端调用上下文：`service`、`method`、`path`、`headers`、`timeout`、`started`、`deadline_exceeded()`

**`grpc::unary_request` / `unary_response`** — Unary 请求/响应载体

**`grpc::streaming_request` / `streaming_response`** — Streaming 请求/响应载体（多消息）

## 客户端超时与取消

`unary_request::timeout` 会写入标准 `grpc-timeout` 请求头，让服务端可从 `call_context` 感知剩余调用时间。该字段是协议级 deadline；客户端如需主动中止本地 HTTP/2 I/O，则使用带 `cancel_token` 的 unary 重载：

```cpp
import cnetmod.coro;
import cnetmod.protocol.grpc.client;

cnetmod::cancel_token token;
cnetmod::grpc::unary_request request{
    .service = "profile.ProfileService",
    .method = "Get",
    .timeout = std::chrono::milliseconds{800},
};
auto response = co_await grpc_client.unary(std::move(request), token);
```

当请求存在统一 `deadline` 时，先用其 `remaining()` 填充 `timeout`，再把同一业务取消源传给 `unary()`；不要只发送 `grpc-timeout` 而让本地 I/O 无限等待。由 deadline 导致的取消映射为 gRPC `deadline_exceeded`，调用方取消映射为 `cancelled`。

## API 参考

### protobuf 编解码

```cpp
// varint 编码
auto encode_varint(std::uint64_t value) -> byte_buffer;
auto decode_varint(std::span<const std::byte> data, std::size_t& pos) -> std::optional<std::uint64_t>;
auto zigzag_encode(std::int64_t value) noexcept -> std::uint64_t;
auto zigzag_decode(std::uint64_t value) noexcept -> std::int64_t;

// 字段序列化
void append_key(byte_buffer& out, std::uint32_t number, wire_type type);
void append_uint64(byte_buffer& out, std::uint32_t number, std::uint64_t value);
void append_string(byte_buffer& out, std::uint32_t number, std::string_view value);
void append_bytes(byte_buffer& out, std::uint32_t number, std::span<const std::byte> value);

// proto schema 解析
auto parse_schema(std::string_view proto_text) -> std::expected<file_def, std::error_code>;
auto decode_message(std::span<const std::byte> data) -> std::expected<std::vector<field>, std::error_code>;
auto visit_message(std::span<const std::byte> data,
    const std::function<void(const field_view&)>& visitor)
    -> std::expected<void, std::error_code>;
```

### gRPC 帧编解码

```cpp
auto encode_frame(std::span<const std::byte> payload, bool compressed = false) -> std::expected<byte_buffer, std::error_code>;
auto decode_frames(std::span<const std::byte> data) -> std::expected<std::vector<message_frame>, std::error_code>;

// 增量流式解码器
class stream_decoder {
    auto feed(std::span<const std::byte> bytes) -> std::expected<std::vector<message_frame>, std::error_code>;
    auto buffered_bytes() const noexcept -> std::size_t;
};

// 高级编解码器
class message_stream_encoder {
    explicit message_stream_encoder(compression_algorithm compression = compression_algorithm::identity);
    auto encode(std::span<const std::byte> message) -> std::expected<byte_buffer, status>;
};

class message_stream_decoder {
    explicit message_stream_decoder(codec_options options = {});
    auto feed(std::span<const std::byte> bytes) -> std::expected<std::vector<byte_buffer>, status>;
};
```

### `grpc::service_router` — 服务端路由

```cpp
explicit service_router(server_options options);
void add_unary(std::string service, std::string method, unary_handler handler);
void add_unary_sync(std::string service, std::string method, sync_unary_handler handler);
void add_unary_sync(std::string service, std::string method, sync_payload_handler handler);
void add_client_streaming(std::string service, std::string method, streaming_handler handler);
void add_server_streaming(std::string service, std::string method, server_streaming_handler handler);
void add_bidi_streaming(std::string service, std::string method, streaming_handler handler);
auto make_http_handler() const -> http::handler_fn;
auto make_http_sync_handler() const -> http::sync_handler_fn;
auto make_h2_sync_handler() const -> http::v2::sync_server_handler;
auto make_h2_request_filter() const -> http::v2::buffered_request_filter;
```

**handler 签名**:
```cpp
using unary_handler = std::function<task<std::expected<byte_buffer, status>>(std::span<const std::byte>, const call_context&)>;
using sync_unary_handler = std::function<std::expected<byte_buffer, status>(std::span<const std::byte>, const call_context&)>;
using sync_payload_handler = std::function<std::expected<byte_buffer, status>(std::span<const std::byte>)>;
using streaming_handler = std::function<task<std::expected<std::vector<byte_buffer>, status>>(std::span<const byte_buffer>, const call_context&)>;
using server_streaming_handler = std::function<task<std::expected<std::vector<byte_buffer>, status>>(std::span<const std::byte>, const call_context&)>;
using server_interceptor = std::function<std::expected<void, status>(const call_context&)>;
```

**`server_options`**: `max_receive_message_bytes`、`max_send_message_bytes`、`accept_gzip`、`interceptors`、`governance`

### 同步 unary 计算与批量 HTTP/2 响应

短小、无需等待 I/O 的业务计算可以用 `add_unary_sync()` 注册，再将
`make_http_sync_handler()` 接到 HTTP router 的 `post_sync()` / `any_sync()`。
同步适配器复用异步入口的完整协议处理，包括消息大小、压缩、metadata、拦截器、
deadline、governance 和 trailers；每次请求仍调用业务函数，不能缓存固定响应冒充计算。
不读取调用上下文的业务可注册单参数 `sync_payload_handler`。配置拦截器或 governance
时仍构造完整上下文；普通调用直接检查 metadata 大小与 timeout，避免构造未使用的副本。

```cpp
service.add_unary_sync("demo.Echo", "Say",
    [](std::span<const std::byte> input, const cnetmod::grpc::call_context&)
        -> std::expected<cnetmod::grpc::byte_buffer, cnetmod::grpc::status>
    {
        return cnetmod::grpc::byte_buffer{input.begin(), input.end()};
    });
router.post_sync("/demo.Echo/Say", service.make_http_sync_handler());
```

HTTP/2 专用同步适配器可减少 HTTP 请求/响应对象转换。以已有 `service` 和 `server` 为例：

```cpp
cnetmod::http::router fallback;
fallback.any("/*path", service.make_http_handler());
server.set_router(std::move(fallback));
server.set_h2_sync_adapter(service.make_h2_sync_handler(), service.make_h2_request_filter());
```

无 middleware、完整小请求体、已注册同步 unary 方法使用此适配器；大请求体、异步方法
和 middleware 继续普通 HTTP 分发。两种同步入口共享校验、调用和响应组装流程。
固定 Content-Type 和成功状态 trailer 使用静态只读字段块；动态状态、压缩和自定义
metadata 每次按结果生成。静态块不包含业务响应体。
HTTP/2 同步适配器关闭自动 Content-Length：每条 gRPC 消息仍有完整长度前缀，
响应仍以带 END_STREAM 的状态 trailer 结束；参见
[gRPC over HTTP2](https://github.com/grpc/grpc/blob/master/doc/PROTOCOL-HTTP2.md)。

HTTP/2 在同步、无 middleware、非 request-stream 路由上最多缓冲 16 KiB 请求体，
可跨读取收齐后批量排队响应。超过阈值立即转回有背压的流式接收，保留先前收到的数据；
批量输出以 64 KiB / 250 微秒阈值触发写入，不设置等待凑批的计时器。
独立写泵允许下一次读取与写入重叠；编码缓冲累计 128 KiB 时等待背压。
完整同步请求已经收到 END_STREAM，消费完成后在所属事件循环按批归还连接流控额度；
异步请求和流式请求仍在消费时归还额度，不能提前增加窗口。
发送窗口不足的响应由连接保存，收到 WINDOW_UPDATE 后推进；单个响应大小受应用限制。
同步回调不得阻塞或等待 I/O；耗时计算使用 executor 与异步 `add_unary()`。
需要异步等待、客户端流或双向流时继续使用 `make_http_handler()`。同步入口遇到异步方法
或流式 HTTP 请求上下文返回 `unimplemented`，不会尝试运行可能挂起的回调。

`proto::visit_message()` 逐字段调用 visitor，`field_view::bytes` 借用输入而不复制未知的
length-delimited 字段；字段对象只在回调内有效，字节视图不能超过输入存储的生命周期。
畸形后缀可能在部分字段已被访问后才报错，因此仅在返回成功后提交业务结果。
`decode_message()` 保留拥有数据的返回类型，并使用同一解析器执行校验。

### `grpc::client` — 客户端

```cpp
explicit client(io_context& ctx, std::string base_url, client_options opts);
auto unary(unary_request req) -> task<std::expected<unary_response, status>>;
auto client_streaming(streaming_request req) -> task<std::expected<unary_response, status>>;
auto server_streaming(unary_request req) -> task<std::expected<streaming_response, status>>;
auto bidi_streaming(streaming_request req) -> task<std::expected<streaming_response, status>>;
void close() noexcept;
```

**`client_options`**: `http`（HTTP/2 选项）、`accept_gzip`、`default_compression`、`request_interceptors`、`response_interceptors`

### 健康检查

```cpp
namespace grpc::health {
    enum class serving_status : std::uint64_t { unknown, serving, not_serving, service_unknown };
    class registry {
        void set(std::string service, serving_status status);
        auto get(std::string_view service) const -> serving_status;
        void set_default(serving_status status);
    };
    void register_service(service_router& router, registry& registry);
}
```

### 反射服务

```cpp
namespace grpc::reflection {
    void install_service(service_router& router, std::vector<std::string> services);
    auto decode_request(std::span<const std::byte> payload) -> std::expected<reflection_request, status>;
    auto encode_list_services_response(std::span<const std::byte> original_request, std::span<const std::string> services) -> byte_buffer;
}
```

### 服务治理（`cnetmod.protocol.grpc.governance.*`）

| 组件 | 类/结构 | 关键 API |
|---|---|---|
| **endpoint** | `endpoint` | `id`, `url`, `weight`, `priority`, `state`, `is_available()` |
| **discovery** | `static_discovery` | `snapshot()`, `replace_snapshot()` |
| **load_balancer** | `load_balancer` | `pick(const static_discovery&) -> std::optional<endpoint>` (加权轮询) |
| **retry** | `retry_policy` | `max_attempts`, `initial_backoff`, `backoff_multiplier`, `allows_retry()`, `backoff_for()` |
| | `retry_budget` | `try_acquire()`, `record_success()`, `available_tokens()` |
| **circuit_breaker** | `circuit_breaker` | `try_acquire()`, `record_success()`, `record_failure()`, `state()` (closed/open/half_open) |
| **admission** | `concurrency_limiter` | `try_acquire() -> std::optional<guard>`, `limit()`, `in_flight()` |
| | `token_bucket` | `try_consume(double tokens)` |
| | `rate_limit_registry` | `set_limit(service, method, rate_limit)`, `try_consume()` |
| **observability** | `call_statistics` | `record_started()`, `record_completed(latency, failed)`, `snapshot()` |
| | `call_statistics_registry` | `for_method(service, method) -> shared_ptr<call_statistics>` |
| **server_policy** | `server_policy` | `begin(call_context) -> expected<call_guard, status>`, `concurrency()`, `rate_limits()`, `statistics()` |
| **governed_client** | `governed_client` | `governed_client(ctx, discovery, balancer, retry, budget, breaker, options)`, `unary(req, idempotent)` |

## 场景 1：gRPC 服务端

```cpp
import std;
import cnetmod.core;
import cnetmod.coro;
import cnetmod.io;
import cnetmod.protocol.http;
import cnetmod.protocol.grpc;

namespace grpc = cnetmod::grpc;

auto echo_handler(std::span<const std::byte> payload, const grpc::call_context&)
    -> cnetmod::task<std::expected<grpc::byte_buffer, grpc::status>>
{
    co_return grpc::byte_buffer(payload.begin(), payload.end());
}

int main() {
    auto ctx = cnetmod::make_io_context();
    grpc::service_router grpc_router(grpc::server_options{.accept_gzip = true});
    grpc_router.add_unary("example.Echo", "Say", echo_handler);

    cnetmod::http::router router;
    router.any("/*path", grpc_router.make_http_handler());

    cnetmod::http::server srv(*ctx);
    srv.listen("0.0.0.0", 50051);
    srv.set_router(std::move(router));
    cnetmod::spawn(*ctx, srv.run());
    ctx->run();
}
```

## 场景 2：gRPC 客户端

```cpp
import std;
import cnetmod.core;
import cnetmod.coro;
import cnetmod.io;
import cnetmod.protocol.grpc;

namespace grpc = cnetmod::grpc;

auto run(cnetmod::io_context& ctx) -> cnetmod::task<void> {
    grpc::client cli(ctx, "http://127.0.0.1:50051");
    auto resp = co_await cli.unary({
        .service = "example.Echo",
        .method = "Say",
        .payload = std::vector<std::byte>{std::byte{'h'}, std::byte{'i'}},
        .timeout = std::chrono::milliseconds(5000),
    });
    if (resp && resp->st.ok()) {
        std::println("got {} bytes", resp->payload.size());
    }
}
```

## 场景 3：拦截器

```cpp
import std;
import cnetmod.protocol.grpc;

namespace grpc = cnetmod::grpc;

auto require_bearer(std::string token) -> grpc::server_interceptor {
    return [token](const grpc::call_context& call) -> std::expected<void, grpc::status> {
        if (grpc::metadata_value(call.headers, "authorization") != token)
            return std::unexpected(grpc::make_status(grpc::status_code::unauthenticated, "bad token"));
        return {};
    };
}

auto inject_bearer(std::string token) -> grpc::client_request_interceptor {
    return [token](grpc::client_call& call) -> std::expected<void, grpc::status> {
        call.headers.emplace("authorization", token);
        return {};
    };
}
```

## 场景 4：governance 治理

```cpp
import std;
import cnetmod.core;
import cnetmod.io;
import cnetmod.protocol.grpc;

namespace grpc = cnetmod::grpc;
namespace gov = cnetmod::grpc::governance;

void governance_demo(cnetmod::io_context& ctx) {
    gov::static_discovery discovery({
        gov::endpoint("svc-1", "http://10.0.0.1:50051", 3),
        gov::endpoint("svc-2", "http://10.0.0.2:50051", 1),
    });
    gov::load_balancer balancer;
    gov::retry_policy retry{.max_attempts = 3, .retryable_status_codes = {grpc::status_code::unavailable}};
    gov::circuit_breaker breaker(gov::circuit_breaker_config{.failure_threshold = 5});

    gov::governed_client client(ctx, discovery, balancer, retry, nullptr, &breaker);
}
```

## 连接池（生产级用法）

### 替代方案：governed_client 多端点管理

gRPC 基于 HTTP/2 多路复用，单个 `grpc::client` 已复用底层 HTTP/2 连接，**无需传统连接池**。生产环境通过 `governed_client` + `static_discovery` + `load_balancer` 实现多端点负载均衡。

**`governed_client` API**（来自 `governed_client.cppm`）：

```cpp
class governed_client {
    governed_client(io_context& ctx, static_discovery& discovery,
        load_balancer& balancer, retry_policy retry = {},
        retry_budget* budget = nullptr,
        circuit_breaker* breaker = nullptr,
        client_options options = {});
    auto unary(unary_request req, bool idempotent = false)
        -> task<std::expected<unary_response, status>>;
};
```

**生产级配置示例**：

```cpp
import std;
import cnetmod.core;
import cnetmod.coro;
import cnetmod.io;
import cnetmod.protocol.grpc;

namespace grpc = cnetmod::grpc;
namespace gov = cnetmod::grpc::governance;

auto run_production_client(cnetmod::io_context& ctx) -> cnetmod::task<void> {
    // 1. 服务发现 — 配置多后端端点
    gov::static_discovery discovery({
        gov::endpoint("svc-1", "http://10.0.0.1:50051", /*weight=*/3),
        gov::endpoint("svc-2", "http://10.0.0.2:50051", /*weight=*/1),
        gov::endpoint("svc-3", "http://10.0.0.3:50051", /*weight=*/2),
    });

    // 2. 加权轮询负载均衡
    gov::load_balancer balancer;

    // 3. 重试策略
    gov::retry_policy retry{
        .max_attempts = 3,
        .initial_backoff = std::chrono::milliseconds(100),
        .max_backoff = std::chrono::milliseconds(5000),
        .backoff_multiplier = 2.0,
        .jitter = 0.2,
        .retryable_status_codes = {grpc::status_code::unavailable},
    };

    // 4. 重试预算 — 防止重试风暴
    gov::retry_budget budget(gov::retry_budget_config{
        .max_tokens = 10,
        .token_ratio = 1,
    });

    // 5. 熔断器 — 连续失败后熔断
    gov::circuit_breaker breaker(gov::circuit_breaker_config{
        .failure_threshold = 5,
        .success_threshold = 2,
        .open_duration = std::chrono::milliseconds(30'000),
        .half_open_max_requests = 1,
    });

    // 6. 创建治理客户端
    gov::governed_client client(ctx, discovery, balancer,
        retry, &budget, &breaker);

    // 7. 发起调用 — 自动负载均衡 + 重试 + 熔断
    auto resp = co_await client.unary({
        .service = "example.Echo",
        .method = "Say",
        .payload = std::vector<std::byte>{std::byte{'h'}, std::byte{'i'}},
        .timeout = std::chrono::milliseconds(5000),
    });

    if (resp && resp->st.ok())
        std::println("got {} bytes", resp->payload.size());
}
```

## 多核服务器部署

### server_context + http::server 模式

gRPC 运行在 HTTP/2 之上，通过 `http::server(server_context&)` 实现多核部署。

**API 签名**（来自 `http_server.cppm` + `grpc_server.cppm`）：

```cpp
// http::server 多核构造
explicit http::server(server_context& sctx);

// gRPC service_router
explicit service_router(server_options options);
void add_unary(std::string service, std::string method, unary_handler handler);
auto make_http_handler() const -> http::handler_fn;
```

**`server_policy` 服务端治理**（来自 `server_policy.cppm`）：

```cpp
class server_policy {
    explicit server_policy(server_policy_options options = {});
    auto begin(const call_context& context) -> std::expected<call_guard, status>;
    auto concurrency() const noexcept -> const concurrency_limiter&;
    auto rate_limits() noexcept -> rate_limit_registry&;
    auto statistics() noexcept -> call_statistics_registry&;
};

struct server_policy_options {
    std::size_t max_concurrent_calls = SIZE_MAX;
};
```

**生产级多核 gRPC 服务器**：

```cpp
import std;
import cnetmod.core;
import cnetmod.coro;
import cnetmod.io;
import cnetmod.executor;
import cnetmod.protocol.http;
import cnetmod.protocol.grpc;

namespace cn = cnetmod;
namespace grpc = cnetmod::grpc;
namespace gov = cnetmod::grpc::governance;

auto echo_handler(std::span<const std::byte> payload, const grpc::call_context&)
    -> cn::task<std::expected<grpc::byte_buffer, grpc::status>>
{
    co_return grpc::byte_buffer(payload.begin(), payload.end());
}

int main() {
    cn::net_init net;

    // 4 worker 线程
    cn::server_context sctx(4, 4);

    // 服务端治理 — 并发限制 + 速率限制 + 可观测性
    auto policy = std::make_shared<gov::server_policy>(gov::server_policy_options{
        .max_concurrent_calls = 1000,
    });

    // 按方法设置速率限制
    policy->rate_limits().set_limit(
        "example.Echo", "Say",
        gov::rate_limit{.tokens_per_second = 500.0, .burst = 100.0});

    // gRPC 路由器
    grpc::service_router grpc_router(grpc::server_options{
        .max_receive_message_bytes = 4 * 1024 * 1024,
        .max_send_message_bytes = 4 * 1024 * 1024,
        .accept_gzip = true,
        .governance = policy,
    });
    grpc_router.add_unary("example.Echo", "Say", echo_handler);

    // HTTP 路由器挂载 gRPC
    cn::http::router router;
    router.any("/*path", grpc_router.make_http_handler());

    // 多核 HTTP 服务器
    cn::http::server srv(sctx);
    auto lr = srv.listen("0.0.0.0", 50051);
    if (!lr) {
        std::println("listen failed: {}", lr.error().message());
        return 1;
    }
    srv.set_router(std::move(router));

    cn::spawn(sctx.accept_io(), srv.run());

    // 定期输出可观测性统计
    cn::spawn(sctx.accept_io(), [&policy](cn::io_context& io) -> cn::task<void> {
        while (true) {
            co_await cn::async_sleep(io, std::chrono::seconds(30));
            auto snap = policy->statistics().snapshot("example.Echo", "Say");
            if (snap) {
                std::println("Echo/Say: started={} completed={} failed={} inflight={}",
                    snap->started, snap->completed, snap->failed, snap->in_flight);
            }
        }
    }(sctx.accept_io()));

    sctx.run();
}
```

## Do's & Don'ts

| Do | Don't |
|---|---|
| 服务端 handler 检查 `call_context::deadline_exceeded()` | 不要在 handler 中执行阻塞操作 |
| 使用 `request_interceptors` 注入认证头 | 不要硬编码 token 到业务逻辑 |
| 生产环境启用 `accept_gzip` 减少带宽 | 不要设置过大的 `max_message_bytes` |
| 使用 `governed_client` 集成治理 | 不要手动实现重试/熔断逻辑 |
| 注册健康检查和反射便于调试 | 不要忽略 `status_code::unavailable` 重试 |
| 多核部署使用 `http::server(server_context&)` | 不要在单线程 server 上跑 CPU 密集型处理 |
| 配置 `server_policy` 限制并发和速率 | 不要无限制接受请求导致过载 |

## 参考示例

- `examples/grpc/security_interceptor.cpp` — mTLS + Bearer Token 拦截器

## 双向交互

需要在请求端结束发送前收到回复时，服务端使用 `add_duplex`，客户端使用 `client::duplex`。`add_bidi_streaming` 的 `duplex_handler` 重载同样支持逐条收发。原有接收消息数组的重载和 `bidi_stream_messages` 保留整批处理语义。两种接口可以挂在同一个 HTTP/2 服务上。

```cpp
namespace grpc = cnetmod::grpc;

auto echo(grpc::stream_reader& read, const grpc::call_context&)
    -> grpc::response_stream
{
    for (;;) {
        auto message = co_await read();
        if (!message) {
            co_yield std::unexpected(message.error());
            co_return;
        }
        if (!*message)
            co_return;
        co_yield std::move(**message);
    }
}

// 在安装通配路由之前，为每个双向方法挂载精确的流式 POST 路由。
grpc_router.add_duplex("example.Echo", "Chat", echo);
grpc_router.mount_streaming(routes);
routes.any("/*path", grpc_router.make_http_handler());
```

这里的 echo 原样返回消息，适用于请求和响应采用相同 protobuf 结构的场景。每次 `read()` 只读一条消息。空 optional 代表对方结束发送，空消息仍是有效消息。读取器和上下文仅在本次调用有效，同一时间只能发起一次读取。框架在 HTTP/2 流控窗口允许时发送数据，并在流结束时写入最终状态。

客户端设置 `http_version_preference::http2_only`，将生成器交给 `co_await client.duplex(std::move(req), handler, token)`。`req.messages` 要留空。生成器用 `co_yield` 发消息，用 `co_await read()` 接回复，返回时关闭发送方向。尚未读取的回复归入结果的 `messages`。客户端双向调用只声明接受 identity 响应编码。消息大小限制按单条计算，HTTP 请求体仍有累计上限。

客户端流用 `add_client_streaming` 的 `client_stream_handler` 重载逐条读取，最终返回一个结果。服务端流用 `add_server_streaming` 的 `server_response_handler` 重载，确认收到一条请求和发送结束信号后，再逐条生成回复。统一用 `mount_streaming` 挂载这三类流式处理器。

完整可执行示例见 [服务端](../../testing/grpc/grpc_interop_server.cpp) 和 [客户端](../../testing/grpc/grpc_interop_client.cpp)。跨进程测试可通过环境变量 `CNETMOD_TEST_GRPC_BACKEND` 指定 `iocp`、`kqueue`、`epoll` 或 `io_uring`。Linux 测试 epoll 时单独配置 `-DCNETMOD_HAS_IO_URING=OFF`。显式指定未编译的后端会使测试失败。

## `async_generator` 流式 RPC 消费

`cnetmod::grpc::client` 新增拉取式流接口，可直接与 `| filter | map | take(n)` 组合：

```cpp
[[nodiscard]] auto server_stream_messages(unary_request req)
    -> async_generator<std::expected<byte_buffer, status>>;
[[nodiscard]] auto bidi_stream_messages(streaming_request req)
    -> async_generator<std::expected<byte_buffer, status>>;
```
