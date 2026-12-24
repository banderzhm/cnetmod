/// cnetmod.io.transfer — Implementation

module;

#include <cnetmod/config.hpp>

#ifdef CNETMOD_PLATFORM_WINDOWS
    #include <Windows.h>
#else
    #include <errno.h>
    #include <fcntl.h>
    #include <sys/mman.h>
    #include <sys/socket.h>
    #include <sys/stat.h>
    #include <unistd.h>
#endif

#ifdef CNETMOD_HAS_IO_URING
    #include <liburing.h>
#endif

module cnetmod.io.transfer;

import std;
import cnetmod.core.error;
import cnetmod.core.buffer;
import cnetmod.core.socket;
import cnetmod.core.address;
import cnetmod.io.io_context;
import cnetmod.io.storage;
import cnetmod.coro.task;
import cnetmod.coro.spawn;
import cnetmod.executor.async_op;
#ifdef CNETMOD_HAS_IO_URING
import cnetmod.io.platform.io_uring;
#endif

namespace cnetmod {

namespace {

// =============================================================================
// Process-local engine registry for zero-copy same-process fast path
// =============================================================================

struct local_region_view
{
    std::byte* base = nullptr;
    std::size_t size = 0;
    std::uint64_t auth_token = 0;
};

auto local_registry_mutex() noexcept -> std::mutex&
{
    static std::mutex mtx;
    return mtx;
}

auto local_registry_map() noexcept -> std::unordered_map<std::uint64_t, local_region_view>&
{
    static std::unordered_map<std::uint64_t, local_region_view> map;
    return map;
}

void register_process_local(std::uint64_t id, local_region_view view)
{
    std::lock_guard lock{local_registry_mutex()};
    local_registry_map()[id] = view;
}

void unregister_process_local(std::uint64_t id) noexcept
{
    std::lock_guard lock{local_registry_mutex()};
    local_registry_map().erase(id);
}

auto lookup_process_local(std::uint64_t id, std::uint64_t auth_token) noexcept
    -> std::optional<local_region_view>
{
    std::lock_guard lock{local_registry_mutex()};
    auto it = local_registry_map().find(id);
    if (it == local_registry_map().end() || it->second.auth_token != auth_token)
        return std::nullopt;
    return it->second;
}

// =============================================================================
// Binary Wire Framing (Fixed 40-byte Request Header + 16-byte ACK)
// =============================================================================

constexpr std::uint32_t kTransferMagic = 0x434E5452U; // "CNTR"

enum class wire_op : std::uint32_t
{
    put_batch = 1,
    get_batch = 2,
    ack       = 3,
};

struct wire_header
{
    std::uint32_t magic = kTransferMagic;
    std::uint32_t op = 0;
    std::uint64_t region_id = 0;
    std::uint64_t auth_token = 0;
    std::uint64_t segment_count = 0;
    std::uint64_t total_bytes = 0;
};
static_assert(sizeof(wire_header) == 40);

struct wire_segment_desc
{
    std::uint64_t remote_offset = 0;
    std::uint64_t length = 0;
};
static_assert(sizeof(wire_segment_desc) == 16);

struct wire_ack
{
    std::uint32_t magic = kTransferMagic;
    std::int32_t status_code = 0; // 0 = OK, else native errno / error code
    std::uint64_t bytes = 0;
};
static_assert(sizeof(wire_ack) == 16);

auto read_exact(io_context& ctx, socket& sock, void* dst, std::size_t len)
    -> task<std::expected<void, std::error_code>>
{
    auto* ptr = static_cast<std::byte*>(dst);
    std::size_t remaining = len;
    while (remaining > 0)
    {
        auto n = co_await async_read(ctx, sock, mutable_buffer{ptr, remaining});
        if (!n)
            co_return std::unexpected(n.error());
        if (*n == 0)
            co_return std::unexpected(make_error_code(errc::end_of_file));
        ptr += *n;
        remaining -= *n;
    }
    co_return std::expected<void, std::error_code>{};
}

auto validate_segments(std::size_t local_size, std::size_t remote_size,
    std::span<const transfer_segment> segments) noexcept
    -> std::expected<std::size_t, std::error_code>
{
    std::size_t total = 0;
    for (const auto& seg : segments)
    {
        if (seg.local_offset > local_size || seg.length > local_size - seg.local_offset)
            return std::unexpected(make_error_code(errc::invalid_argument));
        if (seg.remote_offset > remote_size || seg.length > remote_size - seg.remote_offset)
            return std::unexpected(make_error_code(errc::invalid_argument));
        total += seg.length;
    }
    return total;
}

#ifdef CNETMOD_HAS_IO_URING
// Batched zero-copy scatter-gather send via io_uring_prep_sendmsg_zc:
// submits up to 64 non-contiguous segments in a SINGLE SQE and awaits ONE
// IORING_CQE_F_NOTIF completion for the whole batch (strict TCP stream order).
auto try_uring_sendmsg_zc_batch(io_uring_context& uring_ctx, socket& sock,
    std::span<::iovec> iovs)
    -> task<std::expected<std::size_t, std::error_code>>
{
    struct zc_state
    {
        uring_overlapped ov{};
        std::coroutine_handle<> waiter{};
        int32_t send_res = 0;
        bool done = false;
    };

    ::msghdr msg{};
    msg.msg_iov = iovs.data();
    msg.msg_iovlen = iovs.size();

    zc_state state{};
    state.ov.completion_context = &state;
    state.ov.completion = [](uring_overlapped& ov, int32_t res, std::uint32_t flags) noexcept
    {
        auto& st = *static_cast<zc_state*>(ov.completion_context);
#ifdef IORING_CQE_F_NOTIF
        if ((flags & IORING_CQE_F_NOTIF) != 0U)
        {
            st.done = true;
            if (st.waiter)
            {
                auto h = st.waiter;
                st.waiter = {};
                h.resume();
            }
            return;
        }
        st.send_res = res;
        if ((flags & IORING_CQE_F_MORE) != 0U)
            return; // Wait for final NOTIF CQE before releasing buffers
#else
        (void)flags;
        st.send_res = res;
#endif
        st.done = true;
        if (st.waiter)
        {
            auto h = st.waiter;
            st.waiter = {};
            h.resume();
        }
    };

    auto* sqe = uring_ctx.prepare_sqe();
    if (sqe == nullptr)
        co_return std::unexpected(make_error_code(errc::no_buffer_space));

#ifdef IORING_CQE_F_NOTIF
    ::io_uring_prep_sendmsg_zc(sqe, static_cast<int>(sock.native_handle()),
        &msg, MSG_NOSIGNAL);
#else
    ::io_uring_prep_sendmsg(sqe, static_cast<int>(sock.native_handle()),
        &msg, MSG_NOSIGNAL);
#endif
    ::io_uring_sqe_set_data(sqe, &state.ov);

    if (auto sub = uring_ctx.submit(); !sub)
        co_return std::unexpected(sub.error());

    struct zc_awaiter
    {
        zc_state& st;
        auto await_ready() const noexcept -> bool { return st.done; }
        auto await_suspend(std::coroutine_handle<> h) noexcept -> bool
        {
            if (st.done)
                return false;
            st.waiter = h;
            return true;
        }
        void await_resume() const noexcept {}
    };
    co_await zc_awaiter{state};

    if (state.send_res < 0)
        co_return std::unexpected(make_error_code(from_native_error(-state.send_res)));
    co_return static_cast<std::size_t>(state.send_res);
}

// Batched scatter-read directly into up to 64 destination iovecs in one SQE.
auto uring_readv_once(io_uring_context& uring_ctx, socket& sock,
    std::span<::iovec> iovs)
    -> task<std::expected<std::size_t, std::error_code>>
{
    struct rv_state
    {
        uring_overlapped ov{};
        std::coroutine_handle<> waiter{};
        int32_t res = 0;
        bool done = false;
    };

    rv_state state{};
    state.ov.completion_context = &state;
    state.ov.completion = [](uring_overlapped& ov, int32_t res, std::uint32_t) noexcept
    {
        auto& st = *static_cast<rv_state*>(ov.completion_context);
        st.res = res;
        st.done = true;
        if (st.waiter)
        {
            auto h = st.waiter;
            st.waiter = {};
            h.resume();
        }
    };

    auto* sqe = uring_ctx.prepare_sqe();
    if (sqe == nullptr)
        co_return std::unexpected(make_error_code(errc::no_buffer_space));

    ::io_uring_prep_readv(sqe, static_cast<int>(sock.native_handle()),
        iovs.data(), static_cast<unsigned>(iovs.size()), 0);
    ::io_uring_sqe_set_data(sqe, &state.ov);

    if (auto sub = uring_ctx.submit(); !sub)
        co_return std::unexpected(sub.error());

    struct rv_awaiter
    {
        rv_state& st;
        auto await_ready() const noexcept -> bool { return st.done; }
        auto await_suspend(std::coroutine_handle<> h) noexcept -> bool
        {
            if (st.done)
                return false;
            st.waiter = h;
            return true;
        }
        void await_resume() const noexcept {}
    };
    co_await rv_awaiter{state};

    if (state.res < 0)
        co_return std::unexpected(make_error_code(from_native_error(-state.res)));
    co_return static_cast<std::size_t>(state.res);
}

void advance_iovecs(std::vector<::iovec>& iovs, std::size_t& head, std::size_t bytes) noexcept
{
    while (head < iovs.size() && bytes > 0)
    {
        if (bytes >= iovs[head].iov_len)
        {
            bytes -= iovs[head].iov_len;
            ++head;
        }
        else
        {
            iovs[head].iov_base = static_cast<std::byte*>(iovs[head].iov_base) + bytes;
            iovs[head].iov_len -= bytes;
            bytes = 0;
        }
    }
}
#endif

} // namespace

// =============================================================================
// shared_memory_buffer
// =============================================================================

shared_memory_buffer::~shared_memory_buffer()
{
    close();
}

shared_memory_buffer::shared_memory_buffer(shared_memory_buffer&& other) noexcept
    : name_(std::move(other.name_))
    , data_(std::exchange(other.data_, nullptr))
    , size_(std::exchange(other.size_, 0))
    , owner_(std::exchange(other.owner_, false))
#ifdef CNETMOD_PLATFORM_WINDOWS
    , mapping_handle_(std::exchange(other.mapping_handle_, nullptr))
#else
    , fd_(std::exchange(other.fd_, -1))
#endif
{}

auto shared_memory_buffer::operator=(shared_memory_buffer&& other) noexcept
    -> shared_memory_buffer&
{
    if (this != &other)
    {
        close();
        name_ = std::move(other.name_);
        data_ = std::exchange(other.data_, nullptr);
        size_ = std::exchange(other.size_, 0);
        owner_ = std::exchange(other.owner_, false);
#ifdef CNETMOD_PLATFORM_WINDOWS
        mapping_handle_ = std::exchange(other.mapping_handle_, nullptr);
#else
        fd_ = std::exchange(other.fd_, -1);
#endif
    }
    return *this;
}

auto shared_memory_buffer::create(std::string name, std::size_t size)
    -> std::expected<shared_memory_buffer, std::error_code>
{
    if (name.empty() || size == 0)
        return std::unexpected(make_error_code(errc::invalid_argument));

    shared_memory_buffer buf;
    buf.name_ = std::move(name);
    buf.size_ = size;
    buf.owner_ = true;

#ifdef CNETMOD_PLATFORM_WINDOWS
    const DWORD hi = static_cast<DWORD>((static_cast<std::uint64_t>(size) >> 32) & 0xFFFFFFFFU);
    const DWORD lo = static_cast<DWORD>(static_cast<std::uint64_t>(size) & 0xFFFFFFFFU);
    HANDLE h = ::CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
        hi, lo, buf.name_.c_str());
    if (h == nullptr)
        return std::unexpected(make_error_code(from_native_error(static_cast<int>(::GetLastError()))));
    void* ptr = ::MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, size);
    if (ptr == nullptr)
    {
        const auto err = static_cast<int>(::GetLastError());
        ::CloseHandle(h);
        return std::unexpected(make_error_code(from_native_error(err)));
    }
    buf.mapping_handle_ = h;
    buf.data_ = static_cast<std::byte*>(ptr);
#else
    if (buf.name_.front() != '/')
        buf.name_.insert(buf.name_.begin(), '/');
    const int fd = ::shm_open(buf.name_.c_str(), O_CREAT | O_RDWR, 0600);
    if (fd < 0)
        return std::unexpected(make_error_code(from_native_error(errno)));
    if (::ftruncate(fd, static_cast<off_t>(size)) != 0)
    {
        const int err = errno;
        ::close(fd);
        ::shm_unlink(buf.name_.c_str());
        return std::unexpected(make_error_code(from_native_error(err)));
    }
    void* ptr = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED)
    {
        const int err = errno;
        ::close(fd);
        ::shm_unlink(buf.name_.c_str());
        return std::unexpected(make_error_code(from_native_error(err)));
    }
    buf.fd_ = fd;
    buf.data_ = static_cast<std::byte*>(ptr);
#endif
    return buf;
}

auto shared_memory_buffer::open(std::string name, std::size_t size)
    -> std::expected<shared_memory_buffer, std::error_code>
{
    if (name.empty() || size == 0)
        return std::unexpected(make_error_code(errc::invalid_argument));

    shared_memory_buffer buf;
    buf.name_ = std::move(name);
    buf.size_ = size;
    buf.owner_ = false;

#ifdef CNETMOD_PLATFORM_WINDOWS
    HANDLE h = ::OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, buf.name_.c_str());
    if (h == nullptr)
        return std::unexpected(make_error_code(from_native_error(static_cast<int>(::GetLastError()))));
    void* ptr = ::MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, size);
    if (ptr == nullptr)
    {
        const auto err = static_cast<int>(::GetLastError());
        ::CloseHandle(h);
        return std::unexpected(make_error_code(from_native_error(err)));
    }
    buf.mapping_handle_ = h;
    buf.data_ = static_cast<std::byte*>(ptr);
#else
    if (buf.name_.front() != '/')
        buf.name_.insert(buf.name_.begin(), '/');
    const int fd = ::shm_open(buf.name_.c_str(), O_RDWR, 0600);
    if (fd < 0)
        return std::unexpected(make_error_code(from_native_error(errno)));
    void* ptr = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED)
    {
        const int err = errno;
        ::close(fd);
        return std::unexpected(make_error_code(from_native_error(err)));
    }
    buf.fd_ = fd;
    buf.data_ = static_cast<std::byte*>(ptr);
#endif
    return buf;
}

void shared_memory_buffer::close() noexcept
{
#ifdef CNETMOD_PLATFORM_WINDOWS
    if (data_ != nullptr)
    {
        ::UnmapViewOfFile(data_);
        data_ = nullptr;
    }
    if (mapping_handle_ != nullptr)
    {
        ::CloseHandle(static_cast<HANDLE>(mapping_handle_));
        mapping_handle_ = nullptr;
    }
#else
    if (data_ != nullptr)
    {
        ::munmap(data_, size_);
        data_ = nullptr;
    }
    if (fd_ >= 0)
    {
        ::close(fd_);
        fd_ = -1;
    }
    if (owner_ && !name_.empty())
        ::shm_unlink(name_.c_str());
#endif
    size_ = 0;
    owner_ = false;
    name_.clear();
}

// =============================================================================
// region_ticket serialization
// =============================================================================

auto region_ticket::to_wire() const -> std::string
{
    return std::format("{}|{}|{}|{}|{}|{}|{}|{}",
        host, port, region_id, size, auth_token, process_id,
        static_cast<unsigned>(domain), shm_name);
}

auto region_ticket::from_wire(std::string_view text)
    -> std::expected<region_ticket, std::error_code>
{
    std::array<std::string_view, 8> parts{};
    std::size_t idx = 0;
    std::size_t start = 0;
    while (idx < 7)
    {
        const auto pos = text.find('|', start);
        if (pos == std::string_view::npos)
            return std::unexpected(make_error_code(errc::invalid_argument));
        parts[idx++] = text.substr(start, pos - start);
        start = pos + 1U;
    }
    parts[7] = text.substr(start);

    auto parse_u64 = [](std::string_view sv, std::uint64_t& out) -> bool
    {
        const auto r = std::from_chars(sv.data(), sv.data() + sv.size(), out);
        return r.ec == std::errc{} && r.ptr == sv.data() + sv.size();
    };

    region_ticket t;
    t.host = std::string{parts[0]};
    std::uint64_t port_v = 0, dom_v = 0;
    if (!parse_u64(parts[1], port_v) || port_v > 65535U ||
        !parse_u64(parts[2], t.region_id) ||
        !parse_u64(parts[3], t.size) ||
        !parse_u64(parts[4], t.auth_token) ||
        !parse_u64(parts[5], t.process_id) ||
        !parse_u64(parts[6], dom_v) || dom_v > 3U)
    {
        return std::unexpected(make_error_code(errc::invalid_argument));
    }
    t.port = static_cast<std::uint16_t>(port_v);
    t.domain = static_cast<memory_domain>(dom_v);
    t.shm_name = std::string{parts[7]};
    return t;
}

// =============================================================================
// transfer_engine
// =============================================================================

transfer_engine::transfer_engine(io_context& ctx, transfer_engine_options opts)
    : ctx_(ctx)
    , opts_(std::move(opts))
{}

transfer_engine::~transfer_engine()
{
    stop();
    for (const auto& [id, _] : regions_)
        unregister_process_local(id);
}

auto transfer_engine::current_process_id() noexcept -> std::uint64_t
{
#ifdef CNETMOD_PLATFORM_WINDOWS
    return static_cast<std::uint64_t>(::GetCurrentProcessId());
#else
    return static_cast<std::uint64_t>(::getpid());
#endif
}

auto transfer_engine::generate_auth_token() noexcept -> std::uint64_t
{
    static std::atomic<std::uint64_t> counter{
        static_cast<std::uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count()) ^
        0x9E3779B97F4A7C15ULL};
    std::uint64_t x = counter.fetch_add(0x9E3779B97F4A7C15ULL, std::memory_order_relaxed);
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9ULL;
    x ^= x >> 27;
    x *= 0x94D049BB133111EBULL;
    x ^= x >> 31;
    return x == 0 ? 1ULL : x;
}

auto transfer_engine::listen(std::string_view host, std::uint16_t port)
    -> std::expected<void, std::error_code>
{
    auto addr = ip_address::from_string(host);
    if (!addr)
        return std::unexpected(addr.error());

    auto sock = socket::create(address_family::ipv4, socket_type::stream);
    if (!sock)
        return std::unexpected(sock.error());
    if (auto r = sock->apply_options({.reuse_address = true, .non_blocking = true}); !r)
        return std::unexpected(r.error());
    if (auto r = sock->bind(endpoint{*addr, port}); !r)
        return std::unexpected(r.error());
    if (auto r = sock->listen(); !r)
        return std::unexpected(r.error());
    auto ep = sock->local_endpoint();
    if (!ep)
        return std::unexpected(ep.error());

    listener_ = std::move(*sock);
    bound_port_ = ep->port();
    if (opts_.advertise_host.empty())
        opts_.advertise_host = std::string{host};
    stopped_.store(false, std::memory_order_relaxed);
    return {};
}

auto transfer_engine::local_port() const noexcept -> std::uint16_t
{
    return bound_port_;
}

void transfer_engine::stop() noexcept
{
    stopped_.store(true, std::memory_order_relaxed);
    if (listener_.is_open())
        listener_.close();
    peer_pool_.clear();
}

auto transfer_engine::acquire_peer_socket(const std::string& host,
    std::uint16_t port, bool& reused)
    -> task<std::expected<socket, std::error_code>>
{
    reused = false;
    const auto key = std::format("{}:{}", host, port);
    auto it = peer_pool_.find(key);
    if (it != peer_pool_.end())
    {
        while (!it->second.empty())
        {
            auto sock = std::move(it->second.back());
            it->second.pop_back();
            if (sock.is_open())
            {
                reused = true;
                ++stats_.pooled_conn_hits;
                co_return std::move(sock);
            }
        }
    }

    auto ip = ip_address::from_string(host);
    if (!ip)
        co_return std::unexpected(ip.error());
    auto sock = socket::create(address_family::ipv4, socket_type::stream);
    if (!sock)
        co_return std::unexpected(sock.error());
    (void)sock->apply_options({.non_blocking = true, .no_delay = true});
    if (auto c = co_await async_connect(ctx_, *sock, endpoint{*ip, port}); !c)
        co_return std::unexpected(c.error());
    co_return std::move(*sock);
}

void transfer_engine::release_peer_socket(const std::string& host,
    std::uint16_t port, socket sock) noexcept
{
    if (!sock.is_open() || opts_.max_idle_connections_per_peer == 0)
        return;
    const auto key = std::format("{}:{}", host, port);
    auto& vec = peer_pool_[key];
    if (vec.size() < opts_.max_idle_connections_per_peer)
        vec.push_back(std::move(sock));
}

auto transfer_engine::serve() -> task<void>
{
    while (!stopped_.load(std::memory_order_relaxed) && listener_.is_open())
    {
        auto accepted = co_await async_accept(ctx_, listener_);
        if (!accepted)
        {
            if (stopped_.load(std::memory_order_relaxed))
                co_return;
            continue;
        }
        (void)accepted->apply_options({.non_blocking = true, .no_delay = true});
        spawn(ctx_, handle_connection(std::move(*accepted)));
    }
}

auto transfer_engine::register_memory(void* base, std::size_t size,
    memory_domain domain, std::string shm_name) -> registered_region_handle
{
    static std::atomic<std::uint64_t> global_region_seq{1};
    const auto id = global_region_seq.fetch_add(1U, std::memory_order_relaxed);
    const auto token = generate_auth_token();

    local_region reg{
        .base = static_cast<std::byte*>(base),
        .size = size,
        .auth_token = token,
        .domain = domain,
        .shm_name = shm_name,
    };
    regions_[id] = reg;
    register_process_local(id, {reg.base, reg.size, reg.auth_token});

    return registered_region_handle{
        .region_id = id,
        .base = reg.base,
        .size = reg.size,
        .domain = domain,
        .ticket = region_ticket{
            .host = opts_.advertise_host,
            .port = bound_port_,
            .region_id = id,
            .size = size,
            .auth_token = token,
            .process_id = current_process_id(),
            .domain = domain,
            .shm_name = std::move(shm_name),
        },
    };
}

auto transfer_engine::register_page(page_lease& lease) -> registered_region_handle
{
    return register_memory(lease.data(), lease.size(), memory_domain::host_pinned);
}

auto transfer_engine::register_shared_memory(shared_memory_buffer& shm)
    -> registered_region_handle
{
    return register_memory(shm.data(), shm.size(), memory_domain::shared_memory,
        std::string{shm.name()});
}

void transfer_engine::unregister_memory(std::uint64_t region_id) noexcept
{
    regions_.erase(region_id);
    unregister_process_local(region_id);
}

void transfer_engine::add_transport_plugin(std::shared_ptr<transfer_transport> plugin)
{
    if (plugin)
        plugins_.push_back(std::move(plugin));
}

auto transfer_engine::handle_connection(socket peer) -> task<void>
{
    while (!stopped_.load(std::memory_order_relaxed))
    {
        wire_header hdr{};
        auto hr = co_await read_exact(ctx_, peer, &hdr, sizeof(hdr));
        if (!hr)
            co_return;
        if (hdr.magic != kTransferMagic || hdr.segment_count > 65536U)
            co_return;

        std::vector<wire_segment_desc> descs(static_cast<std::size_t>(hdr.segment_count));
        if (!descs.empty())
        {
            auto dr = co_await read_exact(ctx_, peer, descs.data(),
                descs.size() * sizeof(wire_segment_desc));
            if (!dr)
                co_return;
        }

        auto it = regions_.find(hdr.region_id);
        if (it == regions_.end() || it->second.auth_token != hdr.auth_token)
        {
            wire_ack err_ack{.status_code = -1, .bytes = 0};
            (void)co_await async_write_all(ctx_, peer, const_buffer{&err_ack, sizeof(err_ack)});
            co_return;
        }
        auto& reg = it->second;

        // Validate every segment offset/length against registered region bounds
        std::size_t expected_bytes = 0;
        bool bounds_ok = true;
        for (const auto& d : descs)
        {
            if (d.remote_offset > reg.size || d.length > reg.size - d.remote_offset)
            {
                bounds_ok = false;
                break;
            }
            expected_bytes += static_cast<std::size_t>(d.length);
        }
        if (!bounds_ok || expected_bytes != hdr.total_bytes)
        {
            wire_ack err_ack{.status_code = -2, .bytes = 0};
            (void)co_await async_write_all(ctx_, peer, const_buffer{&err_ack, sizeof(err_ack)});
            co_return;
        }

        if (hdr.op == static_cast<std::uint32_t>(wire_op::put_batch))
        {
            // Zero bounce copy: scatter-read payload directly into target registered region offsets!
#ifdef CNETMOD_HAS_IO_URING
            if (auto* uring_ctx = dynamic_cast<io_uring_context*>(&ctx_);
                uring_ctx != nullptr && !descs.empty())
            {
                std::vector<::iovec> iovs;
                iovs.reserve(descs.size());
                for (const auto& d : descs)
                {
                    if (d.length > 0)
                        iovs.push_back({reg.base + d.remote_offset,
                            static_cast<std::size_t>(d.length)});
                }
                std::size_t head = 0;
                while (head < iovs.size())
                {
                    const std::size_t chunk = std::min<std::size_t>(64U, iovs.size() - head);
                    auto n = co_await uring_readv_once(*uring_ctx, peer,
                        std::span<::iovec>{iovs.data() + head, chunk});
                    if (!n || *n == 0)
                        co_return;
                    advance_iovecs(iovs, head, *n);
                }
            }
            else
#endif
            {
                for (const auto& d : descs)
                {
                    if (d.length == 0)
                        continue;
                    auto rr = co_await read_exact(ctx_, peer,
                        reg.base + d.remote_offset, static_cast<std::size_t>(d.length));
                    if (!rr)
                        co_return;
                }
            }
            wire_ack ok_ack{.status_code = 0, .bytes = expected_bytes};
            auto wr = co_await async_write_all(ctx_, peer, const_buffer{&ok_ack, sizeof(ok_ack)});
            if (!wr)
                co_return;
        }
        else if (hdr.op == static_cast<std::uint32_t>(wire_op::get_batch))
        {
            wire_ack ok_ack{.status_code = 0, .bytes = expected_bytes};
#ifdef CNETMOD_HAS_IO_URING
            if (auto* uring_ctx = dynamic_cast<io_uring_context*>(&ctx_);
                uring_ctx != nullptr && opts_.enable_send_zc &&
                expected_bytes >= opts_.send_zc_threshold)
            {
                if (auto wr = co_await async_write_all(ctx_, peer,
                        const_buffer{&ok_ack, sizeof(ok_ack)}); !wr)
                    co_return;
                std::vector<::iovec> iovs;
                iovs.reserve(descs.size());
                for (const auto& d : descs)
                {
                    if (d.length > 0)
                        iovs.push_back({reg.base + d.remote_offset,
                            static_cast<std::size_t>(d.length)});
                }
                std::size_t head = 0;
                bool zc_ok = true;
                while (head < iovs.size() && zc_ok)
                {
                    const std::size_t chunk = std::min<std::size_t>(64U, iovs.size() - head);
                    auto zr = co_await try_uring_sendmsg_zc_batch(*uring_ctx, peer,
                        std::span<::iovec>{iovs.data() + head, chunk});
                    if (!zr || *zr == 0)
                    {
                        zc_ok = false;
                        break;
                    }
                    advance_iovecs(iovs, head, *zr);
                }
                while (head < iovs.size())
                {
                    auto wr = co_await async_write_all(ctx_, peer,
                        const_buffer{iovs[head].iov_base, iovs[head].iov_len});
                    if (!wr)
                        co_return;
                    ++head;
                }
            }
            else
#endif
            {
                if (auto wr = co_await async_write_all(ctx_, peer,
                        const_buffer{&ok_ack, sizeof(ok_ack)}); !wr)
                    co_return;
                for (const auto& d : descs)
                {
                    if (d.length == 0)
                        continue;
                    auto wr = co_await async_write_all(ctx_, peer,
                        const_buffer{reg.base + d.remote_offset,
                            static_cast<std::size_t>(d.length)});
                    if (!wr)
                        co_return;
                }
            }
        }
        else
        {
            co_return;
        }
    }
}

auto transfer_engine::send_segments_network(socket& sock,
    const registered_region_handle& local,
    std::span<const transfer_segment> segments, std::size_t total_bytes, bool use_zc)
    -> task<std::expected<std::size_t, std::error_code>>
{
    std::size_t total_sent = 0;

#ifdef CNETMOD_HAS_IO_URING
    if (use_zc && total_bytes >= opts_.send_zc_threshold && !segments.empty())
    {
        if (auto* uring_ctx = dynamic_cast<io_uring_context*>(&ctx_))
        {
            std::vector<::iovec> iovs;
            iovs.reserve(segments.size());
            for (const auto& seg : segments)
            {
                if (seg.length > 0)
                    iovs.push_back({
                        const_cast<std::byte*>(local.base + seg.local_offset),
                        seg.length});
            }

            std::size_t head = 0;
            while (head < iovs.size())
            {
                const std::size_t chunk = std::min<std::size_t>(64U, iovs.size() - head);
                auto zr = co_await try_uring_sendmsg_zc_batch(*uring_ctx, sock,
                    std::span<::iovec>{iovs.data() + head, chunk});
                if (!zr)
                {
                    // Transparent fallback for remaining iovecs if kernel rejects SENDMSG_ZC
                    while (head < iovs.size())
                    {
                        auto wr = co_await async_write_all(ctx_, sock,
                            const_buffer{iovs[head].iov_base, iovs[head].iov_len});
                        if (!wr)
                            co_return std::unexpected(wr.error());
                        total_sent += iovs[head].iov_len;
                        ++head;
                    }
                    co_return total_sent;
                }
                if (*zr == 0)
                    co_return std::unexpected(make_error_code(errc::connection_reset));
                total_sent += *zr;
                ++stats_.send_zc_ops;
                advance_iovecs(iovs, head, *zr);
            }
            co_return total_sent;
        }
    }
#else
    (void)total_bytes;
    (void)use_zc;
#endif

    for (const auto& seg : segments)
    {
        if (seg.length == 0)
            continue;
        auto wr = co_await async_write_all(ctx_, sock,
            const_buffer{local.base + seg.local_offset, seg.length});
        if (!wr)
            co_return std::unexpected(wr.error());
        total_sent += seg.length;
    }
    co_return total_sent;
}

auto transfer_engine::put_batch(const registered_region_handle& local,
    const region_ticket& remote, std::span<const transfer_segment> segments)
    -> task<std::expected<std::size_t, std::error_code>>
{
    auto total = validate_segments(local.size, static_cast<std::size_t>(remote.size), segments);
    if (!total)
        co_return std::unexpected(total.error());

    // 0. Check external plugins first (e.g. RDMA / GPUDirect)
    for (const auto& plugin : plugins_)
    {
        if (plugin->can_handle(local, remote))
        {
            auto r = co_await plugin->put_batch(local, remote, segments);
            if (r)
            {
                ++stats_.plugin_ops;
                stats_.bytes_put += *r;
                stats_.segments_transferred += segments.size();
            }
            co_return r;
        }
    }

    // 1. Tier 1: Same-process zero-syscall direct fast path
    if (opts_.enable_local_fast_path && remote.process_id == current_process_id())
    {
        if (auto target = lookup_process_local(remote.region_id, remote.auth_token))
        {
            for (const auto& seg : segments)
            {
                if (seg.length > 0)
                    std::memcpy(target->base + seg.remote_offset,
                        local.base + seg.local_offset, seg.length);
            }
            ++stats_.local_fast_ops;
            stats_.bytes_put += *total;
            stats_.segments_transferred += segments.size();
            co_return *total;
        }
    }

    // 2. Tier 2: Same-host cross-process shared memory zero-copy fast path
    if (opts_.enable_shm_fast_path && !remote.shm_name.empty())
    {
        auto opened = shared_memory_buffer::open(remote.shm_name,
            static_cast<std::size_t>(remote.size));
        if (opened)
        {
            for (const auto& seg : segments)
            {
                if (seg.length > 0)
                    std::memcpy(opened->data() + seg.remote_offset,
                        local.base + seg.local_offset, seg.length);
            }
            ++stats_.shm_ops;
            stats_.bytes_put += *total;
            stats_.segments_transferred += segments.size();
            co_return *total;
        }
    }

    // 3. Tier 3: Cross-host binary zero-copy wire transport (with per-peer connection pool)
    wire_header hdr{
        .magic = kTransferMagic,
        .op = static_cast<std::uint32_t>(wire_op::put_batch),
        .region_id = remote.region_id,
        .auth_token = remote.auth_token,
        .segment_count = segments.size(),
        .total_bytes = *total,
    };
    std::vector<wire_segment_desc> descs;
    descs.reserve(segments.size());
    for (const auto& seg : segments)
        descs.push_back({seg.remote_offset, seg.length});

    for (int attempt = 0; attempt < 2; ++attempt)
    {
        bool reused = false;
        auto sock = co_await acquire_peer_socket(remote.host, remote.port, reused);
        if (!sock)
            co_return std::unexpected(sock.error());

        auto wr = co_await async_write_all(ctx_, *sock, const_buffer{&hdr, sizeof(hdr)});
        if (!wr)
        {
            if (reused && attempt == 0)
                continue; // Retry once on stale pooled socket
            co_return std::unexpected(wr.error());
        }
        if (!descs.empty())
        {
            if (auto dr = co_await async_write_all(ctx_, *sock,
                    const_buffer{descs.data(), descs.size() * sizeof(wire_segment_desc)}); !dr)
                co_return std::unexpected(dr.error());
        }

        auto sent = co_await send_segments_network(*sock, local, segments, *total, opts_.enable_send_zc);
        if (!sent)
            co_return std::unexpected(sent.error());

        wire_ack ack{};
        if (auto ar = co_await read_exact(ctx_, *sock, &ack, sizeof(ack)); !ar)
        {
            if (reused && attempt == 0)
                continue;
            co_return std::unexpected(ar.error());
        }
        if (ack.magic != kTransferMagic || ack.status_code != 0)
            co_return std::unexpected(make_error_code(errc::permission_denied));

        release_peer_socket(remote.host, remote.port, std::move(*sock));
        ++stats_.network_ops;
        stats_.bytes_put += *total;
        stats_.segments_transferred += segments.size();
        co_return *total;
    }
    co_return std::unexpected(make_error_code(errc::connection_reset));
}

auto transfer_engine::get_batch(const registered_region_handle& local,
    const region_ticket& remote, std::span<const transfer_segment> segments)
    -> task<std::expected<std::size_t, std::error_code>>
{
    auto total = validate_segments(local.size, static_cast<std::size_t>(remote.size), segments);
    if (!total)
        co_return std::unexpected(total.error());

    // 0. External plugins
    for (const auto& plugin : plugins_)
    {
        if (plugin->can_handle(local, remote))
        {
            auto r = co_await plugin->get_batch(local, remote, segments);
            if (r)
            {
                ++stats_.plugin_ops;
                stats_.bytes_get += *r;
                stats_.segments_transferred += segments.size();
            }
            co_return r;
        }
    }

    // 1. Same-process fast path
    if (opts_.enable_local_fast_path && remote.process_id == current_process_id())
    {
        if (auto target = lookup_process_local(remote.region_id, remote.auth_token))
        {
            for (const auto& seg : segments)
            {
                if (seg.length > 0)
                    std::memcpy(local.base + seg.local_offset,
                        target->base + seg.remote_offset, seg.length);
            }
            ++stats_.local_fast_ops;
            stats_.bytes_get += *total;
            stats_.segments_transferred += segments.size();
            co_return *total;
        }
    }

    // 2. Shared memory fast path
    if (opts_.enable_shm_fast_path && !remote.shm_name.empty())
    {
        auto opened = shared_memory_buffer::open(remote.shm_name,
            static_cast<std::size_t>(remote.size));
        if (opened)
        {
            for (const auto& seg : segments)
            {
                if (seg.length > 0)
                    std::memcpy(local.base + seg.local_offset,
                        opened->data() + seg.remote_offset, seg.length);
            }
            ++stats_.shm_ops;
            stats_.bytes_get += *total;
            stats_.segments_transferred += segments.size();
            co_return *total;
        }
    }

    // 3. Cross-host network GET_BATCH (with per-peer connection pool + scatter readv)
    wire_header hdr{
        .magic = kTransferMagic,
        .op = static_cast<std::uint32_t>(wire_op::get_batch),
        .region_id = remote.region_id,
        .auth_token = remote.auth_token,
        .segment_count = segments.size(),
        .total_bytes = *total,
    };
    std::vector<wire_segment_desc> descs;
    descs.reserve(segments.size());
    for (const auto& seg : segments)
        descs.push_back({seg.remote_offset, seg.length});

    for (int attempt = 0; attempt < 2; ++attempt)
    {
        bool reused = false;
        auto sock = co_await acquire_peer_socket(remote.host, remote.port, reused);
        if (!sock)
            co_return std::unexpected(sock.error());

        auto wr = co_await async_write_all(ctx_, *sock, const_buffer{&hdr, sizeof(hdr)});
        if (!wr)
        {
            if (reused && attempt == 0)
                continue;
            co_return std::unexpected(wr.error());
        }
        if (!descs.empty())
        {
            if (auto dr = co_await async_write_all(ctx_, *sock,
                    const_buffer{descs.data(), descs.size() * sizeof(wire_segment_desc)}); !dr)
                co_return std::unexpected(dr.error());
        }

        wire_ack ack{};
        if (auto ar = co_await read_exact(ctx_, *sock, &ack, sizeof(ack)); !ar)
        {
            if (reused && attempt == 0)
                continue;
            co_return std::unexpected(ar.error());
        }
        if (ack.magic != kTransferMagic || ack.status_code != 0 || ack.bytes != *total)
            co_return std::unexpected(make_error_code(errc::permission_denied));

        // Scatter-read directly into local destination offsets (zero bounce copy!)
#ifdef CNETMOD_HAS_IO_URING
        if (auto* uring_ctx = dynamic_cast<io_uring_context*>(&ctx_);
            uring_ctx != nullptr && !segments.empty())
        {
            std::vector<::iovec> iovs;
            iovs.reserve(segments.size());
            for (const auto& seg : segments)
            {
                if (seg.length > 0)
                    iovs.push_back({local.base + seg.local_offset, seg.length});
            }
            std::size_t head = 0;
            while (head < iovs.size())
            {
                const std::size_t chunk = std::min<std::size_t>(64U, iovs.size() - head);
                auto n = co_await uring_readv_once(*uring_ctx, *sock,
                    std::span<::iovec>{iovs.data() + head, chunk});
                if (!n)
                    co_return std::unexpected(n.error());
                if (*n == 0)
                    co_return std::unexpected(make_error_code(errc::end_of_file));
                advance_iovecs(iovs, head, *n);
            }
        }
        else
#endif
        {
            for (const auto& seg : segments)
            {
                if (seg.length == 0)
                    continue;
                if (auto rr = co_await read_exact(ctx_, *sock,
                        local.base + seg.local_offset, seg.length); !rr)
                    co_return std::unexpected(rr.error());
            }
        }

        release_peer_socket(remote.host, remote.port, std::move(*sock));
        ++stats_.network_ops;
        stats_.bytes_get += *total;
        stats_.segments_transferred += segments.size();
        co_return *total;
    }
    co_return std::unexpected(make_error_code(errc::connection_reset));
}

auto transfer_engine::stats() const noexcept -> transfer_stats
{
    return stats_;
}

} // namespace cnetmod
