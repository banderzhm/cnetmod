# cnetmod.io.transfer — 零依赖单边张量 / KV-Cache 传输引擎

> 面向 GPU 服务器算子通信、Prefill-Decode KV-Cache 迁移和跨进程大块零拷贝传输的 C++23 单边批量传输底座，零 CUDA/RDMA 编译期依赖。

## 核心原则

1. `import std;` 与 `import cnetmod.io.transfer;` — 100% 跨 Linux / Windows / macOS
2. **三层拓扑自动路由**：同进程零系统调用直写 -> 同机跨进程共享内存（`shared_memory_buffer`）零拷贝直写 -> 跨机按 `(host, port)` 复用长连接池 + `io_uring_prep_sendmsg_zc`（单 SQE 最多 64 块离散零拷贝发送）+ `io_uring_prep_readv` 零拷贝直落目标偏移
3. 支持 `register_page(page_lease&)` 直接复用 `cnetmod.io.storage` 的 4KB 预注册页，打通 NVMe -> 页槽 -> 网络全链路零拷贝
4. 通过 `transfer_transport` 纯虚插件接口支持外挂 RDMA / GPUDirect / NVLink 后端，上层算子零改动

## API 签名

```cpp
export module cnetmod.io.transfer;

namespace cnetmod {

export enum class memory_domain : std::uint8_t {
    host_pageable, host_pinned, shared_memory, device_external
};

export class shared_memory_buffer {
public:
    [[nodiscard]] static auto create(std::string name, std::size_t size)
        -> std::expected<shared_memory_buffer, std::error_code>;
    [[nodiscard]] static auto open(std::string name, std::size_t size)
        -> std::expected<shared_memory_buffer, std::error_code>;
    [[nodiscard]] auto data() noexcept -> std::byte*;
    [[nodiscard]] auto size() const noexcept -> std::size_t;
    [[nodiscard]] auto name() const noexcept -> std::string_view;
};

export struct transfer_segment {
    std::uint64_t local_offset = 0;
    std::uint64_t remote_offset = 0;
    std::size_t length = 0;
};

export struct region_ticket {
    std::string host;
    std::uint16_t port = 0;
    std::uint64_t region_id = 0;
    std::uint64_t size = 0;
    std::uint64_t auth_token = 0;
    std::uint64_t process_id = 0;
    memory_domain domain = memory_domain::host_pageable;
    std::string shm_name;

    [[nodiscard]] auto to_wire() const -> std::string;
    [[nodiscard]] static auto from_wire(std::string_view text)
        -> std::expected<region_ticket, std::error_code>;
};

export class transfer_transport {
public:
    virtual ~transfer_transport() = default;
    [[nodiscard]] virtual auto name() const noexcept -> std::string_view = 0;
    [[nodiscard]] virtual auto can_handle(const registered_region_handle& local,
        const region_ticket& remote) const noexcept -> bool = 0;
    [[nodiscard]] virtual auto put_batch(const registered_region_handle& local,
        const region_ticket& remote, std::span<const transfer_segment> segments)
        -> task<std::expected<std::size_t, std::error_code>> = 0;
    [[nodiscard]] virtual auto get_batch(const registered_region_handle& local,
        const region_ticket& remote, std::span<const transfer_segment> segments)
        -> task<std::expected<std::size_t, std::error_code>> = 0;
};

export class transfer_engine {
public:
    explicit transfer_engine(io_context& ctx, transfer_engine_options opts = {});
    [[nodiscard]] auto listen(std::string_view host = "127.0.0.1", std::uint16_t port = 0)
        -> std::expected<void, std::error_code>;
    auto serve() -> task<void>;
    void stop() noexcept;

    [[nodiscard]] auto register_memory(void* base, std::size_t size,
        memory_domain domain = memory_domain::host_pageable, std::string shm_name = {})
        -> registered_region_handle;
    [[nodiscard]] auto register_page(page_lease& lease) -> registered_region_handle;
    [[nodiscard]] auto register_shared_memory(shared_memory_buffer& shm) -> registered_region_handle;
    void unregister_memory(std::uint64_t region_id) noexcept;
    void add_transport_plugin(std::shared_ptr<transfer_transport> plugin);

    [[nodiscard]] auto put_batch(const registered_region_handle& local,
        const region_ticket& remote, std::span<const transfer_segment> segments)
        -> task<std::expected<std::size_t, std::error_code>>;
    [[nodiscard]] auto get_batch(const registered_region_handle& local,
        const region_ticket& remote, std::span<const transfer_segment> segments)
        -> task<std::expected<std::size_t, std::error_code>>;
    [[nodiscard]] auto stats() const noexcept -> transfer_stats;
};

} // namespace cnetmod
```

## 参数说明

| 参数 / 字段 | 说明 |
|-------------|------|
| `transfer_segment` | 离散块描述符：`(local_offset, remote_offset, length)`，支持零拼接批量发散/聚集 |
| `region_ticket` | 带 `auth_token` 与边界信息的远端区域能力令牌，可通过 HTTP/gRPC/Redis 控制面传递 |
| `enable_send_zc` / `send_zc_threshold` | 是否在 Linux `io_uring` 上启用 `SENDMSG_ZC` 零拷贝及字节阈值（默认 16KB） |
| `max_idle_connections_per_peer` | 按 `(host, port)` 复用的长连接池上限（默认 8） |
| `add_transport_plugin` | 注册外部 RDMA / GPUDirect 传输插件，优先于内置 SHM/TCP 路由 |

## 可运行示例

```cpp
import std;
import cnetmod.io.io_context;
import cnetmod.io.transfer;
import cnetmod.coro.task;

auto transfer_kv_blocks(cnetmod::transfer_engine& engine,
    const cnetmod::registered_region_handle& local_kv,
    const cnetmod::region_ticket& remote_kv,
    std::span<const cnetmod::transfer_segment> blocks) -> cnetmod::task<void>
{
    // 一次提交多个非连续 KV-Cache 块直写远端偏移（同机自动走 SHM，跨机走长连接池 + SENDMSG_ZC）
    auto bytes = co_await engine.put_batch(local_kv, remote_kv, blocks);
    (void)bytes;
}
```

## CMake 启用方式

属于核心运行时组件 `cnetmod_runtime`，**默认启用，无需额外协议开关**。
