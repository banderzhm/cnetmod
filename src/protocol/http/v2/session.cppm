export module cnetmod.protocol.http.v2.session;

import std;
import cnetmod.core.socket;
import cnetmod.core.buffer;
import cnetmod.io.io_context;
import cnetmod.coro.task;
import cnetmod.coro.cancel;
import cnetmod.coro.task_group;
import cnetmod.coro.mutex;
import cnetmod.utils.concurrent_containers.atomic_rw_latch;
import cnetmod.protocol.http.semantics;
import cnetmod.protocol.http.v2.frame;
import cnetmod.protocol.http.v2.settings;
import cnetmod.protocol.http.v2.header_compression;
import cnetmod.protocol.http.v2.stream;

export namespace cnetmod::http::v2 {
struct server_request
{
    std::uint32_t stream_id{};
    std::vector<header_field> headers;
    std::vector<std::byte> body;
    std::shared_ptr<cnetmod::http::request_body_stream> body_stream;
};

/// Flyweight metadata with compile-time static-storage and const qualification.
/// Unlike a borrowed span, this factory cannot accept a request-local array.
class static_header_fields
{
public:
    constexpr static_header_fields() noexcept = default;

    template <auto& Fields>
    [[nodiscard]] static constexpr auto from() noexcept -> static_header_fields
    {
        static_assert(std::is_const_v<std::remove_reference_t<decltype(Fields)>>,
            "static HTTP/2 header fields must be immutable");
        return static_header_fields{std::span<const header_field>{Fields}};
    }

    [[nodiscard]] constexpr auto fields() const noexcept -> std::span<const header_field>
    {
        return fields_;
    }

    [[nodiscard]] constexpr auto empty() const noexcept -> bool
    {
        return fields_.empty();
    }

private:
    constexpr explicit static_header_fields(std::span<const header_field> fields) noexcept
        : fields_(fields) {}

    std::span<const header_field> fields_;
};

struct server_response
{
    std::uint32_t status = 200;
    std::array<header_field, 6> inline_headers{};
    std::uint8_t inline_header_count = 0;
    std::vector<header_field> headers;
    std::vector<header_field> trailers;
    std::vector<std::byte> body;
    std::string body_text;
    /// Borrowed only by the synchronous server path. session::queue_response
    /// consumes or promotes it before the handler's reusable builder is reset.
    std::string_view borrowed_body_text;
    /// Borrowed Content-Type for the synchronous zero-alloc server path.
    std::string_view borrowed_content_type;
    cnetmod::http::borrowed_lease body_lease;
    std::shared_ptr<const std::string> shared_body;
    std::shared_ptr<cnetmod::http::response_body_source> body_source;
    static_header_fields static_headers;
    static_header_fields static_trailers;
    /// Complete HPACK block for a fixed response shape. When present, the
    /// fields above are ignored and no per-response encoding is performed.
    std::shared_ptr<const preencoded_header_block> preencoded_headers;
    /// Non-owning HPACK block kept alive by `body_lease` (zero-atomic fast path).
    const preencoded_header_block* borrowed_preencoded_headers = nullptr;
    using direct_body_writer_fn =
        std::size_t (*)(char* dst, std::size_t max_bytes, const void* ctx) noexcept;
    direct_body_writer_fn direct_body_writer = nullptr;
    std::size_t direct_body_max_bytes = 0;
    alignas(8) std::array<std::byte, 24U> direct_body_ctx{};
    bool automatic_content_length = true;
    bool has_extended_state = false;

    void reset_extended() noexcept
    {
        inline_header_count = 0;
        if (!headers.empty())
            headers.clear();
        if (!trailers.empty())
            trailers.clear();
        if (!body.empty())
            body.clear();
        if (!body_text.empty())
            body_text.clear();
        if (body_lease)
            body_lease.reset();
        if (shared_body)
            shared_body.reset();
        if (body_source)
            body_source.reset();
        static_headers = {};
        static_trailers = {};
        if (preencoded_headers)
            preencoded_headers.reset();
        borrowed_preencoded_headers = nullptr;
        has_extended_state = false;
    }

    void reset_fast() noexcept
    {
        status = 200;
        borrowed_body_text = {};
        borrowed_content_type = {};
        direct_body_writer = nullptr;
        direct_body_max_bytes = 0;
        automatic_content_length = true;
        if (has_extended_state)
            reset_extended();
    }
};

using server_handler =
    std::function<cnetmod::task<server_response>(server_request)>;
using streaming_server_handler = std::function<cnetmod::task<server_response>(
    server_request, cnetmod::cancel_token&)>;
/// Server integration variant that borrows request storage for the duration of
/// the awaited call, allowing connection-local header capacity reuse.
using borrowed_streaming_server_handler =
    std::function<cnetmod::task<server_response>(
        server_request&, cnetmod::cancel_token&)>;
using sync_server_handler = std::function<std::optional<server_response>(
    server_request&, cnetmod::cancel_token&)>;
/// Zero-move synchronous handler variant that populates a session-owned
/// reusable `server_response`, eliminating per-request struct moves and
/// `std::string` destructors on hot HTTP/2 paths.
using sync_server_handler_into = std::function<bool(
    std::span<const header_field>, std::span<const std::byte>,
    cnetmod::cancel_token&, server_response&)>;
using buffered_request_filter = std::function<bool(std::span<const header_field>)>;
using transport_reader =
    std::function<cnetmod::task<std::expected<std::size_t, std::error_code>>(
        cnetmod::mutable_buffer)>;
using transport_writer =
    std::function<cnetmod::task<std::expected<void, std::error_code>>(
        cnetmod::const_buffer)>;
/// Optional vectored transport. When installed, large shared and dynamically
/// owned string response bodies are framed by reference and handed to the
/// transport together with the owned frame bytes instead of being copied into
/// the outbound buffer first.
using transport_gather_writer =
    std::function<cnetmod::task<std::expected<void, std::error_code>>(
        std::span<const cnetmod::const_buffer>)>;
using direct_transport_writer =
    std::function<std::expected<std::size_t, std::error_code>(
        cnetmod::const_buffer)>;
/// Returns bytes read (>0), 0 on EOF, or std::nullopt on EAGAIN/would-block.
using direct_transport_reader =
    std::function<std::expected<std::optional<std::size_t>, std::error_code>(
        cnetmod::mutable_buffer)>;

/// RFC 9113 connection state machine.  It is transport-neutral at the frame
/// layer and owns all stream and HPACK state on the connection's io_context.
class session
{
public:
    session(cnetmod::io_context& context, cnetmod::socket& socket,
        server_handler handler = {}, transport_reader reader = {},
        transport_writer writer = {});
    session(cnetmod::io_context& context, cnetmod::socket& socket,
        streaming_server_handler handler,
        cnetmod::http::request_body_stream_options body_options = {},
        transport_reader reader = {}, transport_writer writer = {});
    session(cnetmod::io_context& context, cnetmod::socket& socket,
        borrowed_streaming_server_handler handler,
        cnetmod::http::request_body_stream_options body_options = {},
        transport_reader reader = {}, transport_writer writer = {},
        sync_server_handler sync_handler = {},
        bool buffer_complete_requests = false,
        buffered_request_filter buffer_filter = {});

    /// Sentinel returned by a direct_transport_writer when it consumed the
    /// entire plaintext buffer (e.g. sealed into a TLS BIO) but the underlying
    /// socket still needs an async flush.
    static constexpr std::size_t direct_write_needs_flush =
        std::numeric_limits<std::size_t>::max();

    /// Install a vectored writer used whenever borrowed body segments are
    /// queued. Call before run(); the regular writer remains the fallback.
    void set_gather_writer(transport_gather_writer writer);
    /// Install a non-blocking direct writer for small contiguous flushes when
    /// no background write is in flight. Returns 0 on EAGAIN/would-block.
    void set_direct_writer(direct_transport_writer writer);
    /// Install a non-blocking direct reader for draining immediately-available
    /// socket data without an async reactor round-trip.
    void set_direct_reader(direct_transport_reader reader);
    /// Install a zero-move synchronous handler that writes into the session's
    /// reusable `server_response`.
    void set_sync_handler_into(sync_server_handler_into handler);

    [[nodiscard]] auto run(std::span<const std::byte> initial = {})
        -> cnetmod::task<void>;
    [[nodiscard]] auto receive(std::span<const std::byte> bytes)
        -> std::expected<void, std::error_code>;
    [[nodiscard]] auto take_outbound() -> std::vector<std::byte>;
    [[nodiscard]] auto peer_settings() const noexcept -> const settings&;
    [[nodiscard]] auto local_settings() noexcept -> settings&;

private:
    struct ready_request
    {
        std::uint32_t stream_id{};
        std::vector<header_field> headers;
        bool detached = false;
        const std::vector<header_field>* cached_headers{};
    };

    [[nodiscard]] auto process_frame(frame_header header,
        std::span<const std::byte> payload, bool complete_body_follows = false)
        -> std::expected<void, std::error_code>;
    [[nodiscard]] auto
    validate_headers(std::span<const header_field> fields) const
        -> std::error_code;
    [[nodiscard]] auto dispatch_ready() -> cnetmod::task<void>;
    void finish_response(std::uint32_t stream_id);
    std::array<std::uint32_t, 128> early_resets_{};
    std::size_t next_reset_{};
    void start_streaming_request(std::uint32_t stream_id);
    auto start_response_write(std::uint32_t stream_id, server_response response) -> bool;
    [[nodiscard]] auto write_response(std::uint32_t stream_id,
        server_response response, cnetmod::cancel_token& cancellation)
        -> cnetmod::task<std::expected<void, std::error_code>>;
    void queue_response(std::uint32_t stream_id, server_response& response,
        bool detached = false);
    void queue_response(std::uint32_t stream_id, server_response&& response,
        bool detached = false)
    {
        queue_response(stream_id, response, detached);
    }
    auto queue_response_data(std::uint32_t stream_id, server_response& response,
        std::size_t& offset, bool detached = false) -> bool;
    void drain_pending_responses();
    auto queue_response_trailers(std::uint32_t stream_id, const server_response& response)
        -> std::expected<void, std::error_code>;
    [[nodiscard]] auto flush_outbound()
        -> cnetmod::task<std::expected<void, std::error_code>>;
    [[nodiscard]] auto try_flush_direct()
        -> std::expected<bool, std::error_code>;
    [[nodiscard]] auto flush_batched_outbound()
        -> cnetmod::task<std::expected<void, std::error_code>>;
    [[nodiscard]] auto write_outbound_locked()
        -> cnetmod::task<std::expected<void, std::error_code>>;
    void schedule_flow_credit(std::uint32_t stream_id, std::size_t bytes);
    [[nodiscard]] auto return_flow_credit()
        -> cnetmod::task<std::expected<void, std::error_code>>;
    void close_streaming_bodies() noexcept;
    [[nodiscard]] auto shutdown_streaming()
        -> cnetmod::task<void>;
    void queue_connection_error(std::uint32_t code);
    void queue_frame(frame_header header, std::span<const std::byte> payload);
    /// Queue a DATA frame whose payload stays in `owner`'s storage.
    void queue_borrowed_frame(frame_header header,
        std::span<const std::byte> payload,
        const std::shared_ptr<const std::string>& owner);
    /// Queue a DATA frame whose payload stays pinned by a zero-atomic worker lease.
    void queue_borrowed_frame(frame_header header,
        std::span<const std::byte> payload,
        cnetmod::http::borrowed_lease lease);
    /// Owned plus borrowed bytes waiting for the next transport write.
    [[nodiscard]] auto pending_outbound_bytes() const noexcept -> std::size_t;
    [[nodiscard]] auto acquire_request_headers()
        -> std::vector<header_field>;
    void release_request_headers(std::vector<header_field> headers) noexcept;

    cnetmod::io_context* context_{};
    cnetmod::socket* socket_{};
    transport_reader reader_;
    transport_writer writer_;
    direct_transport_writer direct_writer_;
    direct_transport_reader direct_reader_;
    settings local_{};
    settings peer_{};
    header_compression decoder_{};
    header_compression encoder_{};
    std::pmr::unsynchronized_pool_resource stream_pool_;
    std::pmr::unordered_map<std::uint32_t, stream> streams_;

    struct pending_response
    {
        server_response response;
        std::size_t offset{};
    };

    std::unordered_map<std::uint32_t, pending_response> pending_responses_;
    std::vector<ready_request> ready_requests_;
    std::vector<ready_request> dispatch_ready_scratch_;
    server_handler handler_;
    streaming_server_handler streaming_handler_;
    borrowed_streaming_server_handler borrowed_streaming_handler_;
    sync_server_handler sync_handler_;
    sync_server_handler_into sync_handler_into_;
    server_response sync_response_{};
    bool buffer_complete_requests_ = false;
    buffered_request_filter buffer_filter_;
    cnetmod::http::request_body_stream_options body_options_{};
    std::unique_ptr<cnetmod::task_group> background_;
    std::uint32_t active_header_handlers_{};
    cnetmod::async_mutex writer_mutex_;
    struct raw_byte_buffer
    {
        std::byte* ptr_{};
        std::size_t size_{};
        std::size_t cap_{};

        raw_byte_buffer() noexcept = default;
        ~raw_byte_buffer() noexcept { delete[] ptr_; }
        raw_byte_buffer(const raw_byte_buffer&) = delete;
        auto operator=(const raw_byte_buffer&) -> raw_byte_buffer& = delete;
        raw_byte_buffer(raw_byte_buffer&& o) noexcept
            : ptr_(o.ptr_), size_(o.size_), cap_(o.cap_)
        {
            o.ptr_ = nullptr;
            o.size_ = 0;
            o.cap_ = 0;
        }
        auto operator=(raw_byte_buffer&& o) noexcept -> raw_byte_buffer&
        {
            if (this != &o)
            {
                delete[] ptr_;
                ptr_ = o.ptr_;
                size_ = o.size_;
                cap_ = o.cap_;
                o.ptr_ = nullptr;
                o.size_ = 0;
                o.cap_ = 0;
            }
            return *this;
        }

        [[nodiscard]] auto data() noexcept -> std::byte* { return ptr_; }
        [[nodiscard]] auto data() const noexcept -> const std::byte* { return ptr_; }
        [[nodiscard]] auto size() const noexcept -> std::size_t { return size_; }
        [[nodiscard]] auto capacity() const noexcept -> std::size_t { return cap_; }
        [[nodiscard]] auto empty() const noexcept -> bool { return size_ == 0; }
        [[nodiscard]] auto begin() noexcept -> std::byte* { return ptr_; }
        [[nodiscard]] auto begin() const noexcept -> const std::byte* { return ptr_; }
        [[nodiscard]] auto end() noexcept -> std::byte* { return ptr_ + size_; }
        [[nodiscard]] auto end() const noexcept -> const std::byte* { return ptr_ + size_; }
        void clear() noexcept { size_ = 0; }
        void swap(raw_byte_buffer& o) noexcept
        {
            std::swap(ptr_, o.ptr_);
            std::swap(size_, o.size_);
            std::swap(cap_, o.cap_);
        }
        void reserve(std::size_t new_cap)
        {
            if (new_cap <= cap_)
                return;
            auto* next = new std::byte[new_cap];
            if (size_ > 0)
                std::memcpy(next, ptr_, size_);
            delete[] ptr_;
            ptr_ = next;
            cap_ = new_cap;
        }
        void resize_uninitialized(std::size_t new_size)
        {
            if (new_size > cap_)
                reserve(std::max(new_size, std::max<std::size_t>(cap_ * 2U, 16384U)));
            size_ = new_size;
        }
        void append(const std::byte* src, std::size_t n)
        {
            if (n == 0)
                return;
            const auto old = size_;
            resize_uninitialized(old + n);
            std::memcpy(ptr_ + old, src, n);
        }
        template <typename It>
        void insert(std::byte*, It first, It last)
        {
            const auto n = static_cast<std::size_t>(last - first);
            if (n == 0)
                return;
            append(std::to_address(first), n);
        }
    };

    std::vector<std::byte> input_;
    raw_byte_buffer outbound_;
    raw_byte_buffer write_buffer_;
    /// A borrowed payload transmitted after outbound_[0, offset). The owner
    /// keeps the bytes alive until the write that carries them completes.
    struct borrowed_segment
    {
        std::size_t offset{};
        std::span<const std::byte> data;
        std::shared_ptr<const std::string> owner;
        cnetmod::http::borrowed_lease lease;
    };
    std::vector<borrowed_segment> outbound_borrowed_;
    std::vector<borrowed_segment> write_borrowed_;
    std::size_t outbound_borrowed_bytes_ = 0;
    std::vector<cnetmod::const_buffer> write_parts_;
    transport_gather_writer gather_writer_;
    bool writer_active_ = false;
    bool transport_flush_pending_ = false;
    std::vector<std::byte> header_block_;
    std::vector<header_field> response_headers_;
    std::vector<header_field> response_trailers_;
    std::vector<std::byte> encoded_headers_;
    std::vector<std::vector<header_field>> request_header_pool_;
    std::vector<std::pair<std::uint32_t, std::size_t>> pending_flow_credit_;
    cnetmod::concurrent_containers::atomic_rw_latch flow_credit_latch_;
    bool flow_credit_scheduled_ = false;
    std::uint32_t continuation_stream_id_ = 0;
    bool continuation_end_stream_ = false;
    std::uint32_t last_peer_stream_id_ = 0;
    std::int32_t receive_window_ = 65'535;
    std::int32_t send_window_ = 65'535;
    bool received_settings_ = false;
    bool goaway_received_ = false;
    bool received_preface_ = false;
    std::string fast_ct_indexed_value_;
    bool fast_ct_indexed_valid_ = false;
};
} // namespace cnetmod::http::v2
