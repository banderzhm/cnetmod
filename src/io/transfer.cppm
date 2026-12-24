/// cnetmod.io.transfer — Zero-Dependency One-Sided Tensor / KV-Cache Transfer Engine
///
/// Modeled after Mooncake Transfer Engine / NVIDIA NIXL, built natively on C++23
/// Modules & coroutines with ZERO compile-time CUDA/NCCL/libibverbs dependencies:
///   1. memory_region + region_ticket:
///      Memory-domain-aware capability token (`host_pageable`, `host_pinned`,
///      `shared_memory`, `device_external`), seamlessly accepting `page_lease`
///      from `cnetmod.io.storage` for NVMe -> Page -> Network zero-copy pipelines.
///   2. One-sided scatter-gather `put_batch` / `get_batch`:
///      Transfers hundreds of non-contiguous KV-Cache / tensor blocks directly
///      into/out of remote offsets with zero payload coalescing & zero receiver bounce copy.
///   3. Three-tier automatic topology routing + pluggable `transfer_transport`:
///      - Same-process direct scatter-gather fast path
///      - Same-host cross-process shared memory (`shm_open` / `CreateFileMapping`)
///      - Cross-host binary zero-copy wire transport (scatter-gather TCP + optional
///        `io_uring` `SEND_ZC` fast path with automatic fallback)
///      - Pure-virtual `transfer_transport` plugin hook for external RDMA/GPUDirect backends.

module;

#include <cnetmod/config.hpp>

export module cnetmod.io.transfer;

import std;
import cnetmod.core.error;
import cnetmod.core.buffer;
import cnetmod.core.socket;
import cnetmod.core.address;
import cnetmod.io.io_context;
import cnetmod.io.storage;
import cnetmod.coro.task;

namespace cnetmod {

// =============================================================================
// Memory Domain & Shared Memory Region
// =============================================================================

export enum class memory_domain : std::uint8_t
{
    host_pageable   = 0,
    host_pinned     = 1, // e.g., registered_page_pool / page_lease / cudaHostAlloc
    shared_memory   = 2, // Cross-process POSIX shm / Windows FileMapping
    device_external = 3, // External GPU/accelerator buffer handled by a transport plugin
};

/// Cross-platform RAII shared-memory buffer for zero-copy same-host IPC.
export class shared_memory_buffer
{
public:
    shared_memory_buffer() noexcept = default;
    ~shared_memory_buffer();

    shared_memory_buffer(const shared_memory_buffer&) = delete;
    auto operator=(const shared_memory_buffer&) -> shared_memory_buffer& = delete;
    shared_memory_buffer(shared_memory_buffer&& other) noexcept;
    auto operator=(shared_memory_buffer&& other) noexcept -> shared_memory_buffer&;

    /// Create a new named shared-memory segment of `size` bytes.
    [[nodiscard]] static auto create(std::string name, std::size_t size)
        -> std::expected<shared_memory_buffer, std::error_code>;

    /// Open an existing named shared-memory segment of `size` bytes.
    [[nodiscard]] static auto open(std::string name, std::size_t size)
        -> std::expected<shared_memory_buffer, std::error_code>;

    [[nodiscard]] auto valid() const noexcept -> bool { return data_ != nullptr; }
    explicit operator bool() const noexcept { return valid(); }

    [[nodiscard]] auto data() noexcept -> std::byte* { return data_; }
    [[nodiscard]] auto data() const noexcept -> const std::byte* { return data_; }
    [[nodiscard]] auto size() const noexcept -> std::size_t { return size_; }
    [[nodiscard]] auto name() const noexcept -> std::string_view { return name_; }

    void close() noexcept;

private:
    std::string name_;
    std::byte* data_ = nullptr;
    std::size_t size_ = 0;
    bool owner_ = false;
#ifdef CNETMOD_PLATFORM_WINDOWS
    void* mapping_handle_ = nullptr;
#else
    int fd_ = -1;
#endif
};

// =============================================================================
// Transfer Descriptors & Capability Ticket
// =============================================================================

export struct transfer_segment
{
    std::uint64_t local_offset = 0;
    std::uint64_t remote_offset = 0;
    std::size_t length = 0;
};

export struct region_ticket
{
    std::string host;
    std::uint16_t port = 0;
    std::uint64_t region_id = 0;
    std::uint64_t size = 0;
    std::uint64_t auth_token = 0;
    std::uint64_t process_id = 0;
    memory_domain domain = memory_domain::host_pageable;
    std::string shm_name; // Non-empty when backed by shared_memory_buffer

    /// Compact ASCII wire encoding suitable for HTTP/gRPC/Redis control planes.
    [[nodiscard]] auto to_wire() const -> std::string;
    [[nodiscard]] static auto from_wire(std::string_view text)
        -> std::expected<region_ticket, std::error_code>;
};

export struct registered_region_handle
{
    std::uint64_t region_id = 0;
    std::byte* base = nullptr;
    std::size_t size = 0;
    memory_domain domain = memory_domain::host_pageable;
    region_ticket ticket{};
};

// =============================================================================
// Pluggable External Transport Backend (e.g., RDMA / GPUDirect / NVLink plugin)
// =============================================================================

export class transfer_transport
{
public:
    virtual ~transfer_transport() = default;

    [[nodiscard]] virtual auto name() const noexcept -> std::string_view = 0;

    [[nodiscard]] virtual auto can_handle(const registered_region_handle& local,
        const region_ticket& remote) const noexcept -> bool = 0;

    [[nodiscard]] virtual auto put_batch(const registered_region_handle& local,
        const region_ticket& remote,
        std::span<const transfer_segment> segments)
        -> task<std::expected<std::size_t, std::error_code>> = 0;

    [[nodiscard]] virtual auto get_batch(const registered_region_handle& local,
        const region_ticket& remote,
        std::span<const transfer_segment> segments)
        -> task<std::expected<std::size_t, std::error_code>> = 0;
};

// =============================================================================
// transfer_engine — One-Sided Scatter-Gather Transfer Engine
// =============================================================================

export struct transfer_engine_options
{
    std::string advertise_host = "127.0.0.1";
    bool enable_local_fast_path = true;
    bool enable_shm_fast_path = true;
    bool enable_send_zc = true; // Use io_uring SENDMSG_ZC on Linux when supported
    std::size_t send_zc_threshold = 16384;
    std::size_t max_idle_connections_per_peer = 8;
};

export struct transfer_stats
{
    std::uint64_t local_fast_ops = 0;
    std::uint64_t shm_ops = 0;
    std::uint64_t network_ops = 0;
    std::uint64_t plugin_ops = 0;
    std::uint64_t send_zc_ops = 0;
    std::uint64_t pooled_conn_hits = 0;
    std::uint64_t bytes_put = 0;
    std::uint64_t bytes_get = 0;
    std::uint64_t segments_transferred = 0;
};

export class transfer_engine
{
public:
    explicit transfer_engine(io_context& ctx,
        transfer_engine_options opts = {});
    ~transfer_engine();

    transfer_engine(const transfer_engine&) = delete;
    auto operator=(const transfer_engine&) -> transfer_engine& = delete;

    /// Bind and listen for incoming one-sided PUT_BATCH / GET_BATCH requests.
    [[nodiscard]] auto listen(std::string_view host = "127.0.0.1",
        std::uint16_t port = 0) -> std::expected<void, std::error_code>;

    [[nodiscard]] auto local_port() const noexcept -> std::uint16_t;

    /// Run the server accept loop until `stop()` is called.
    auto serve() -> task<void>;

    void stop() noexcept;

    /// Register a caller-owned memory buffer for one-sided remote access.
    [[nodiscard]] auto register_memory(void* base, std::size_t size,
        memory_domain domain = memory_domain::host_pageable,
        std::string shm_name = {}) -> registered_region_handle;

    /// Register a 4KB-aligned `page_lease` from `cnetmod.io.storage` directly
    /// as a pinned transfer region (NVMe -> page_lease -> network zero-copy).
    [[nodiscard]] auto register_page(page_lease& lease) -> registered_region_handle;

    /// Register a cross-process `shared_memory_buffer` for same-host zero-copy IPC.
    [[nodiscard]] auto register_shared_memory(shared_memory_buffer& shm)
        -> registered_region_handle;

    void unregister_memory(std::uint64_t region_id) noexcept;

    /// Attach an optional external transport plugin (e.g., RDMA / GPUDirect).
    /// Checked first before built-in SHM / TCP transports.
    void add_transport_plugin(std::shared_ptr<transfer_transport> plugin);

    /// One-sided scatter-gather PUT: writes `segments` from `local` straight
    /// into `remote` offsets with zero payload coalescing & zero receiver bounce.
    [[nodiscard]] auto put_batch(const registered_region_handle& local,
        const region_ticket& remote,
        std::span<const transfer_segment> segments)
        -> task<std::expected<std::size_t, std::error_code>>;

    /// One-sided scatter-gather GET: pulls `segments` from `remote` offsets
    /// straight into `local` offsets.
    [[nodiscard]] auto get_batch(const registered_region_handle& local,
        const region_ticket& remote,
        std::span<const transfer_segment> segments)
        -> task<std::expected<std::size_t, std::error_code>>;

    [[nodiscard]] auto stats() const noexcept -> transfer_stats;

private:
    struct local_region
    {
        std::byte* base = nullptr;
        std::size_t size = 0;
        std::uint64_t auth_token = 0;
        memory_domain domain = memory_domain::host_pageable;
        std::string shm_name;
    };

    auto handle_connection(socket peer) -> task<void>;
    auto acquire_peer_socket(const std::string& host, std::uint16_t port,
        bool& reused) -> task<std::expected<socket, std::error_code>>;
    void release_peer_socket(const std::string& host, std::uint16_t port,
        socket sock) noexcept;
    auto send_segments_network(socket& sock, const registered_region_handle& local,
        std::span<const transfer_segment> segments, std::size_t total_bytes, bool use_zc)
        -> task<std::expected<std::size_t, std::error_code>>;

    [[nodiscard]] static auto current_process_id() noexcept -> std::uint64_t;
    [[nodiscard]] static auto generate_auth_token() noexcept -> std::uint64_t;

    io_context& ctx_;
    transfer_engine_options opts_;
    socket listener_;
    std::uint16_t bound_port_ = 0;
    std::atomic<bool> stopped_{false};
    std::uint64_t next_region_id_ = 1;
    std::unordered_map<std::uint64_t, local_region> regions_;
    std::unordered_map<std::string, std::vector<socket>> peer_pool_;
    std::vector<std::shared_ptr<transfer_transport>> plugins_;
    transfer_stats stats_{};
};

} // namespace cnetmod
