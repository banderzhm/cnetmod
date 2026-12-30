module;

#include <cnetmod/config.hpp>

export module cnetmod.protocol.http:router;

import std;
import cnetmod.protocol.http.semantics;
import :parser;
import :request;
import :response;
import :multipart;
import :sse;
import cnetmod.core.error;
import cnetmod.core.buffer;
import cnetmod.core.socket;
import cnetmod.io.io_context;
import cnetmod.coro.task;
import cnetmod.coro.cancel;
import cnetmod.coro.generator;
import cnetmod.coro.timer;
import cnetmod.utils.flat_map;
import cnetmod.utils.concurrent_containers.atomic_rw_latch;

namespace cnetmod::http {
/**
 * @brief Describes the lifecycle of a Server-Sent Events response stream.
 */
export enum class sse_stream_state
{
    not_started,
    committing,
    open,
    failed,
    closed
};

/**
 * @brief Bounds the lifetime and socket write latency of one SSE response.
 */
export struct sse_stream_options
{
    std::chrono::milliseconds max_duration{120000};
    std::chrono::milliseconds write_timeout{5000};
};

export class request_context;
export class sse_stream;
export using sse_handler_fn =
    std::function<task<void>(request_context&, sse_stream&)>;

/**
 * @brief Continues a successful cleartext HTTP/1.1 protocol upgrade.
 *
 * The HTTP server writes the 101 response, stops its receive operation, and
 * transfers ownership of the socket together with bytes already read beyond
 * the HTTP request.  The continuation runs on the connection's event loop.
 */
export using connection_upgrade_handler =
    std::function<task<void>(io_context&, socket, std::string)>;

/// Protocol upgrade handler that receives compact ownership of the HTTP
/// request headers after the complete route and middleware chain has returned.
export using connection_upgrade_handler_with_headers = std::function<task<void>(
    io_context&, socket, std::string, request_header_snapshot)>;

/**
 * @brief Protocol-agnostic zero-coroutine stream callbacks for upgraded
 * connections that can process incoming buffers directly inside the io_uring
 * CQE callback and seamlessly hand off to a coroutine handler on backpressure
 * or unsupported framing.
 */
export struct upgraded_stream_vtable
{
    enum class action : std::uint8_t
    {
        keep_open = 0,
        close = 1,
        handoff = 2,
    };

    action (*on_data)(void* state, int fd, std::span<std::byte> chunk) noexcept{};
    void (*take_handoff)(void* state, std::string& initial, std::string& pending_send){};
    connection_upgrade_handler_with_headers (*take_fallback)(void* state){};
    void (*destroy)(void* state) noexcept{};
};

export struct upgraded_stream_ops
{
    using action = upgraded_stream_vtable::action;

    void* state{};
    const upgraded_stream_vtable* vtable{};
};

/**
 * @brief Owns typed values whose lifetime is exactly one HTTP request.
 *
 * Middleware may bind an authenticated principal or another request service.
 * Explicit request ownership remains correct when a coroutine resumes on a
 * different thread and prevents cross-request state leakage.
 */
export class request_scope
{
public:
    template <typename T>
    void bind(std::shared_ptr<T> value)
    {
        if (!value)
            throw std::invalid_argument("request-scoped value cannot be null");
        values_.insert_or_assign(std::type_index{typeid(T)}, std::move(value));
    }

    template <typename T>
    [[nodiscard]] auto find() const noexcept -> const T*
    {
        const auto found = values_.find(std::type_index{typeid(T)});
        return found == values_.end()
            ? nullptr
            : static_cast<const T*>(found->second.get());
    }

private:
    std::unordered_map<std::type_index, std::shared_ptr<void>> values_;
};

/**
 * @brief Immutable, type-indexed policy values attached to one route.
 *
 * Metadata is declared where a route is registered and read by middleware
 * after route matching, so authentication, authorization, rate limiting and
 * documentation derive from one declaration instead of parallel path lists.
 * Each type appears at most once; adding a value of an existing type replaces
 * the earlier value.
 */
export class endpoint_metadata
{
public:
    endpoint_metadata() = default;

    /**
     * @brief Creates metadata from a list of heterogeneous policy values.
     */
    template <typename... Values>
    requires(sizeof...(Values) > 0 &&
        (!std::same_as<std::remove_cvref_t<Values>, endpoint_metadata> && ...))
    explicit endpoint_metadata(Values... values)
    {
        (add(std::move(values)), ...);
    }

    /**
     * @brief Adds or replaces the value of type T.
     */
    template <typename T>
    auto add(T value) -> endpoint_metadata&
    {
        const std::type_index key{typeid(T)};
        auto stored = std::make_shared<const T>(std::move(value));
        for (auto& [type, item] : items_)
        {
            if (type == key)
            {
                item = std::move(stored);
                return *this;
            }
        }
        items_.emplace_back(key, std::move(stored));
        return *this;
    }

    /**
     * @brief Returns the value of type T, or null when it was not declared.
     */
    template <typename T>
    [[nodiscard]] auto find() const noexcept -> const T*
    {
        const std::type_index key{typeid(T)};
        for (const auto& [type, item] : items_)
            if (type == key)
                return static_cast<const T*>(item.get());
        return nullptr;
    }

    /**
     * @brief Reports whether a value of type T was declared.
     */
    template <typename T>
    [[nodiscard]] auto contains() const noexcept -> bool
    {
        return find<T>() != nullptr;
    }

    [[nodiscard]] auto empty() const noexcept -> bool
    {
        return items_.empty();
    }

    [[nodiscard]] auto size() const noexcept -> std::size_t
    {
        return items_.size();
    }

private:
    std::vector<std::pair<std::type_index, std::shared_ptr<const void>>> items_;
};

/**
 * @brief One registered route as seen by middleware and documentation tools.
 */
export struct endpoint
{
    /// Matched method; empty for routes registered with router::any().
    std::optional<http_method> method;
    /// Canonical route pattern such as /api/orders/:id.
    std::string pattern;
    /// Optional stable operation name for logs, metrics and API documents.
    std::string name;
    endpoint_metadata metadata;
};

/**
 * @brief Declares that a route is reachable without credentials.
 *
 * Authentication middleware skips credential parsing entirely.
 */
export struct allow_anonymous
{
};

/**
 * @brief Declares that credentials are optional for a route.
 *
 * A valid credential binds the principal and an absent credential continues
 * anonymously. Presented invalid credentials are rejected by default; the
 * authentication middleware may explicitly opt into anonymous fallback.
 */
export struct optional_authentication
{
};

/**
 * @brief Declares the permissions an authenticated caller must hold.
 *
 * Every entry of all_of must match. When any_of is non-empty, at least one of
 * its entries must match. Segments support the `*` wildcard.
 */
export struct required_permissions
{
    std::vector<std::string> all_of;
    std::vector<std::string> any_of;
};

/**
 * @brief Stable operation name used by logs, metrics and API documents.
 */
export struct endpoint_name
{
    std::string value;
};

export struct stream_post_target { std::string path; };
export struct stream_post_dispatch
{
    std::function<task<response>(std::string)> invoke;
};

export struct route_params
{
    struct inline_param
    {
        std::string_view key;
        std::string_view value;
    };
    static constexpr std::size_t inline_capacity = 4;

    std::array<inline_param, inline_capacity> inline_named;
    std::uint8_t inline_count{0};
    cnetmod::flat_map<std::string, std::string, std::less<>> named;
    std::string wildcard;
    /// Endpoint selected by the router; null when no route matched. The
    /// router owns it for its whole lifetime, which outlives every request,
    /// so requests borrow it instead of sharing ownership (a per-request
    /// shared_ptr copy contended one control block across all workers).
    const endpoint* matched = nullptr;

    void set_inline(std::string_view key, std::string_view value)
    {
        for (std::uint8_t i = 0; i < inline_count; ++i)
        {
            if (inline_named[i].key == key)
            {
                inline_named[i].value = value;
                return;
            }
        }
        if (inline_count < inline_capacity)
        {
            inline_named[inline_count].key = key;
            inline_named[inline_count].value = value;
            ++inline_count;
            return;
        }
        named[std::string(key)] = std::string(value);
    }

    [[nodiscard]] auto param_count() const noexcept -> std::size_t
    {
        return static_cast<std::size_t>(inline_count) + named.size();
    }

    [[nodiscard]] auto get(std::string_view key) const noexcept
        -> std::string_view;
};

export class request_context
{
public:
    request_context(io_context& ctx, socket& sock, request_parser& parser,
        response& resp, route_params params,
        std::shared_ptr<request_body_stream> body_stream = {});
    request_context(io_context& ctx, socket& sock, std::string_view method,
        std::string_view uri, const header_map& headers,
        std::string_view body, response& resp, route_params params,
        std::shared_ptr<request_body_stream> body_stream = {});
    request_context(io_context& ctx, socket& sock, std::string_view method,
        std::string_view uri, std::span<const request_header_view> headers,
        std::string_view body, response& resp, route_params params,
        std::shared_ptr<request_body_stream> body_stream = {});
    [[nodiscard]] auto method() const noexcept -> std::string_view;
    [[nodiscard]] auto method_enum() const noexcept -> std::optional<http_method>;
    [[nodiscard]] auto path() const noexcept -> std::string_view;
    [[nodiscard]] auto query_string() const noexcept -> std::string_view;
    [[nodiscard]] auto uri() const noexcept -> std::string_view;
    [[nodiscard]] auto headers() const -> const header_map&;
    /// Raw borrowed headers, when this context was constructed from views.
    /// Views remain valid for this request; owning/parser contexts return empty.
    [[nodiscard]] auto borrowed_header_views() const noexcept
        -> std::span<const request_header_view>;
    [[nodiscard]] auto body() const -> std::string_view;
    [[nodiscard]] auto has_body_stream() const noexcept -> bool;
    /// Keep a streaming request alive while a pull-based response consumes it.
    [[nodiscard]] auto share_body_stream() const noexcept -> std::shared_ptr<request_body_stream>;
    [[nodiscard]] auto receive_body_chunk()
        -> task<std::optional<request_body_chunk>>;
    [[nodiscard]] auto read_full_body() -> task<std::string_view>;
    [[nodiscard]] auto body_stream_error() const noexcept -> std::error_code;
    [[nodiscard]] auto received_body_bytes() const noexcept -> std::size_t;
    [[nodiscard]] auto get_header(std::string_view key) const -> std::string_view;
    [[nodiscard]] auto param(std::string_view name) const noexcept
        -> std::string_view;
    [[nodiscard]] auto wildcard() const noexcept -> std::string_view;
    [[nodiscard]] auto params() const noexcept -> const route_params&;
    /**
     * @brief Returns the matched endpoint, or null for unmatched requests.
     *
     * The router selects the endpoint before middleware runs, so middleware
     * can enforce policy declared on the route.
     */
    [[nodiscard]] auto endpoint() const noexcept -> const http::endpoint*;
    [[nodiscard]] auto scope() -> request_scope&;
    [[nodiscard]] auto scope() const noexcept -> const request_scope&;
    void text(int status_code, std::string_view text_body);
    void json(int status_code, std::string_view json_body);
    void respond(const prepared_response& value);

    /// Takes ownership of an already-serialized body instead of copying it.
    /// Constrained to std::string rvalues so literals and views keep using
    /// the string_view overload without ambiguity.
    template <class Body>
    requires std::same_as<Body, std::string>
    void json(int status_code, Body&& json_body)
    {
        json_owned(status_code, std::move(json_body));
    }

    void json_owned(int status_code, std::string json_body);
    void html(int status_code, std::string_view html_body);
    void redirect(std::string_view location, int code = 302);
    void not_found();
    /**
     * Returns true after SSE header delivery has been attempted.
     *
     * A true result is conservative: callers must not fall back to a regular
     * HTTP response because part of the streaming header may already be on the
     * wire, including when the stream state is failed.
     */
    [[nodiscard]] auto sse_started() const noexcept -> bool;
    /**
     * Returns the current Server-Sent Events stream state.
     */
    [[nodiscard]] auto sse_state() const noexcept -> sse_stream_state;
    auto sse_begin(int status_code = status::ok) -> task<bool>;
    auto sse_send(std::string_view data, std::string_view event = {})
        -> task<bool>;
    auto sse_json(std::string_view json_payload, std::string_view event = {})
        -> task<bool>;
    auto sse_comment(std::string_view comment) -> task<bool>;
    auto sse_heartbeat() -> task<bool>;
    /**
     * @brief Sends the terminal event and completes the HTTP response body.
     *
     * On HTTP/1.1 this also writes the final chunk marker. The underlying
     * keep-alive connection remains reusable after the logical response ends.
     */
    auto sse_done() -> task<bool>;

    /**
     * @brief Runs a dynamically selected SSE response with bounded lifetime.
     *
     * Call this only after authentication, parameter validation, and resource
     * lookup have selected streaming for the current request. Before this call,
     * the handler may still produce an ordinary HTTP error response. During the
     * call, the stream handler and total-duration watchdog are joined through
     * structured concurrency; no background watchdog outlives the request.
     */
    auto with_sse(sse_handler_fn handler,
        sse_stream_options options = {}) -> task<void>;
    [[nodiscard]] auto parse_form()
        -> std::expected<const form_data*, std::error_code>;
    [[nodiscard]] auto resp() noexcept -> response&;
    [[nodiscard]] auto io_ctx() noexcept -> io_context&;
    [[nodiscard]] auto raw_socket() noexcept -> socket&;
    [[nodiscard]] auto can_upgrade_connection() const noexcept -> bool;
    /**
     * @brief Transfer a cleartext HTTP/1.1 connection to another protocol.
     *
     * The route must prepare a 101 response before returning. Streaming
     * request bodies, HTTP/2 and TLS transports are deliberately rejected;
     * protocol modules should expose a typed helper instead of application
     * code calling this primitive directly.
     */
    void upgrade_connection(connection_upgrade_handler handler);
    void upgrade_connection(connection_upgrade_handler_with_headers handler);
    [[nodiscard]] auto can_upgrade_fast_stream() const noexcept -> bool;
    void upgrade_fast_stream(upgraded_stream_ops ops) noexcept;
    /// IP address of the TCP peer (the proxy when one is in front); empty
    /// when the socket has no peer. Use resolve_client_ip() for the client.
    [[nodiscard]] auto peer_address() const -> std::string;
    /// Request-scoped budget. Nested services should constrain and forward it
    /// instead of starting independent relative timeouts.
    [[nodiscard]] auto request_deadline() const noexcept -> const cnetmod::deadline&;
    void set_deadline(cnetmod::deadline value) noexcept;
    [[nodiscard]] auto cancellation_token() -> cnetmod::cancel_token&;

    /**
     * @brief Cancels direct and registered downstream operations of this request.
     *
     * Terminal for the request. The request must outlive all child operations.
     */
    void cancel_pending_operations() noexcept;

    /**
     * @brief Runs an owned factory with an independent request-linked token.
     *
     * Cancelled completion returns to the event loop before unlinking its
     * registration, including exceptional completion resumed by cancellation.
     */
    template <class Factory>
    auto with_deadline(cnetmod::deadline child_deadline, Factory operation)
        -> decltype(cnetmod::with_deadline(std::declval<io_context&>(),
            std::declval<cnetmod::deadline>(), std::declval<Factory&>()))
    {
        cnetmod::cancel_token token;
        operation_registration registration{*this, token};
        using operation_type = std::invoke_result_t<Factory&, cnetmod::cancel_token&>;
        using result_type = decltype(std::declval<operation_type&>().handle().promise().result());
        std::optional<result_type> result;
        std::exception_ptr failure;
        try
        {
            result.emplace(co_await cnetmod::with_deadline(ctx_,
                deadline_.constrain(child_deadline),
                std::invoke(operation, token), token));
        }
        catch (...)
        {
            failure = std::current_exception();
        }
        if (token.is_cancelled())
            co_await cnetmod::post_awaitable{ctx_};
        if (failure)
            std::rethrow_exception(failure);
        co_return std::move(*result);
    }

    template <class Factory>
    auto with_deadline(Factory operation)
        -> decltype(cnetmod::with_deadline(std::declval<io_context&>(),
            std::declval<cnetmod::deadline>(), std::declval<Factory&>()))
    {
        co_return co_await with_deadline(
            deadline_, std::move(operation));
    }

    [[nodiscard]] auto trace_id() const noexcept -> std::string_view;
    void set_trace_id(std::string value);
    /// W3C Trace Context fields. They are populated by the optional tracing
    /// middleware and remain empty for applications that do not opt in.
    [[nodiscard]] auto trace_span_id() const noexcept -> std::string_view;
    [[nodiscard]] auto trace_flags() const noexcept -> std::uint8_t;
    [[nodiscard]] auto trace_state() const noexcept -> std::string_view;
    void set_trace_context(std::string trace_id, std::string span_id,
        std::uint8_t flags, std::string state = {});
    /// TCP peer endpoint as "address:port" for access logs and tracing; it is
    /// the proxy when one is in front. Use resolve_client_ip() for identity.
    [[nodiscard]] auto client_address() const -> std::string;

private:
    friend class sse_stream;
    friend class router;
    friend class server;
    using stream_write_fn = std::function<task<
        std::expected<void, std::error_code>>(
        std::string_view, cnetmod::cancel_token&)>;
    void configure_sse(sse_stream_options options);
    void set_stream_writer(stream_write_fn writer);
    void enable_connection_upgrade(upgraded_stream_ops* fast_sink = nullptr) noexcept;

    struct connection_upgrade_state
    {
        connection_upgrade_handler_with_headers handler;
        request_header_snapshot headers;
    };

    [[nodiscard]] auto take_connection_upgrade()
        -> std::optional<connection_upgrade_state>;
    [[nodiscard]] auto take_upgrade_headers() -> request_header_snapshot;
    void expire_sse() noexcept;
    auto write_sse_bytes(std::string_view bytes) -> task<bool>;
    auto write_sse_frame(std::string frame) -> task<bool>;
    void drain_available_body_chunks() const;
    void init_path_query(std::string_view uri);
    io_context& ctx_;
    socket& sock_;
    response& resp_;
    route_params params_;
    request_parser* parser_{};
    const header_map* headers_ptr_{};
    std::span<const request_header_view> header_views_{};
    mutable header_map materialized_headers_;
    mutable bool header_views_materialized_{};
    std::string_view method_;
    mutable std::string body_storage_;
    mutable std::string_view body_;
    std::shared_ptr<request_body_stream> body_stream_;
    std::string_view uri_;
    std::string_view path_;
    std::string_view query_;
    mutable bool body_stream_drained_ = false;
    cnetmod::deadline deadline_{};
    bool connection_upgrade_enabled_{};
    upgraded_stream_ops* fast_upgrade_sink_{};

    struct operation_registration;

    struct extended_state
    {
        std::optional<form_data> form_cache;
        sse_stream_state sse_state = sse_stream_state::not_started;
        bool sse_chunked = false;
        stream_write_fn stream_writer;
        connection_upgrade_handler_with_headers connection_upgrade;
        deadline sse_deadline{};
        std::chrono::milliseconds sse_write_timeout{5000};
        cnetmod::cancel_token cancellation;
        request_scope scope;
        concurrent_containers::atomic_rw_latch operations_latch;
        operation_registration* operations{};
        std::atomic<bool> operations_cancelled{false};
        std::string trace_id;
        std::string trace_span_id;
        std::string trace_state;
        std::uint8_t trace_flags{};
    };

    [[nodiscard]] auto extended() -> extended_state&;
    [[nodiscard]] auto extended_if() noexcept -> extended_state*;
    [[nodiscard]] auto extended_if() const noexcept -> const extended_state*;

    struct operation_registration
    {
        request_context* owner{};
        cnetmod::cancel_token& token;
        operation_registration* previous{};
        operation_registration* next{};
        operation_registration(request_context& request, cnetmod::cancel_token& cancellation) noexcept;
        ~operation_registration();
        operation_registration(const operation_registration&) = delete;
        auto operator=(const operation_registration&) -> operation_registration& = delete;
    };

    std::unique_ptr<extended_state> extended_;
};

/**
 * @brief Writes one Server-Sent Events response through a request context.
 *
 * The stream does not own the request context. It centralizes the conservative
 * commit state, lazy stream start, named event delivery, heartbeat frames, and
 * terminal frame. Payload serialization remains an application concern. Use
 * request_context::with_sse() when SSE is selected dynamically so the stream
 * also receives a structured total-duration watchdog.
 */
export class sse_stream
{
public:
    /**
     * @brief Binds the stream to a request context for the handler lifetime.
     */
    explicit sse_stream(request_context& context,
        sse_stream_options options = {}) noexcept;

    sse_stream(const sse_stream&) = delete;
    auto operator=(const sse_stream&) -> sse_stream& = delete;

    /**
     * @brief Reports whether SSE header delivery has been attempted.
     *
     * Once true, callers must not fall back to a regular HTTP response, even
     * when the header or first frame failed to reach the peer.
     */
    [[nodiscard]] auto started() const noexcept -> bool;

    /**
     * @brief Returns the current response stream state.
     */
    [[nodiscard]] auto state() const noexcept -> sse_stream_state;

    /**
     * @brief Commits the SSE response headers if the stream has not started.
     */
    auto begin(int status_code = status::ok) -> task<bool>;

    /**
     * @brief Sends one data frame, optionally with a named event.
     */
    auto send(std::string_view payload, std::string_view event = {})
        -> task<bool>;

    /**
     * @brief Sends one SSE comment frame.
     */
    auto comment(std::string_view value) -> task<bool>;

    /**
     * @brief Sends the standard heartbeat comment frame.
     */
    auto heartbeat() -> task<bool>;

    /**
     * @brief Sends the terminal frame and completes this logical response.
     *
     * A successful call makes an HTTP/1.1 client observe end-of-body without
     * waiting for the transport connection to close.
     */
    auto finish() -> task<bool>;

    /**
     * @brief Creates a callback suitable for incremental producer output.
     *
     * The callback is request-scoped and must not outlive this stream or its
     * route handler. Use the Application task supervisor for longer-lived
     * producers and stop them before the request completes.
     */
    [[nodiscard]] auto callback(std::string event = {})
        -> std::function<task<bool>(std::string_view)>;

    /**
     * @brief Pipes payloads from a C++23 async_generator<std::string> directly
     *        into this SSE response stream with backpressure.
     *
     * Stops pulling immediately if the client disconnects, destroying `source`
     * so upstream producers (e.g. OpenAI `chat_chunks`, Kafka `records`) abort.
     */
    auto pipe_from(async_generator<std::string> source,
        std::string_view event = {}, bool finish_on_end = true) -> task<bool>;

private:
    request_context* context_;
};

export using handler_fn = std::function<task<void>(request_context&)>;
export using sync_handler_fn = std::function<void(request_context&)>;
export using next_fn = std::function<task<void>()>;
export using middleware_fn =
    std::function<task<void>(request_context&, next_fn)>;

namespace detail {
    enum class segment_kind
    {
        exact,
        param,
        wildcard
    };

    struct segment
    {
        segment_kind kind;
        std::string value;
    };

    struct route_score
    {
        int wildcard_count = 0;
        int param_count = 0;
        int literal_count = 0;
        int segment_count = 0;
        int method_cost = 0;
        std::uint64_t order = 0;
    };
} // namespace detail

export struct match_result
{
    handler_fn handler;
    sync_handler_fn sync_handler;
    route_params params;
    std::optional<request_body_stream_options> request_stream;
};

/**
 * @brief A request that matched no route.
 *
 * status is 404 when the path is unknown and 405 when the path exists for
 * other methods; allowed lists those methods (the server has already set the
 * Allow header).
 */
export struct unmatched_request
{
    int status = status::not_found;
    std::vector<http_method> allowed;
};

/// Writes the response for an unmatched request in the application envelope.
export using unmatched_handler_fn =
    std::function<task<void>(request_context&, const unmatched_request&)>;

export class router
{
public:
    router() = default;

    /**
     * @brief Installs the response writer for 404 / 405.
     *
     * The default writes plain-text bodies. The Allow header of a 405 is always
     * set by the server before the handler runs.
     */
    void on_unmatched(unmatched_handler_fn handler);
    [[nodiscard]] auto unmatched_handler() const -> unmatched_handler_fn;

    /**
     * Route registration. Metadata declared here is exposed to middleware
     * through request_context::endpoint() after the route matches.
     */
    auto get(std::string_view pattern, handler_fn fn,
        endpoint_metadata metadata = {}) -> router&;
    auto post(std::string_view pattern, handler_fn fn,
        endpoint_metadata metadata = {}) -> router&;
    auto put(std::string_view pattern, handler_fn fn,
        endpoint_metadata metadata = {}) -> router&;
    auto del(std::string_view pattern, handler_fn fn,
        endpoint_metadata metadata = {}) -> router&;
    auto patch(std::string_view pattern, handler_fn fn,
        endpoint_metadata metadata = {}) -> router&;
    auto any(std::string_view pattern, handler_fn fn,
        endpoint_metadata metadata = {}) -> router&;

    /// Register allocation-free handlers for endpoints that complete without
    /// suspension. Middleware still works; without middleware the server calls
    /// these directly and creates no handler coroutine frame.
    auto get_sync(std::string_view pattern, sync_handler_fn fn,
        endpoint_metadata metadata = {}) -> router&;
    auto post_sync(std::string_view pattern, sync_handler_fn fn,
        endpoint_metadata metadata = {}) -> router&;
    auto put_sync(std::string_view pattern, sync_handler_fn fn,
        endpoint_metadata metadata = {}) -> router&;
    auto del_sync(std::string_view pattern, sync_handler_fn fn,
        endpoint_metadata metadata = {}) -> router&;
    auto patch_sync(std::string_view pattern, sync_handler_fn fn,
        endpoint_metadata metadata = {}) -> router&;
    auto any_sync(std::string_view pattern, sync_handler_fn fn,
        endpoint_metadata metadata = {}) -> router&;

    /// Register an immutable GET response. Without middleware, transports may
    /// deliver it without constructing a request context or invoking a
    /// type-erased handler; with middleware it retains normal response
    /// semantics through the generated synchronous handler.
    auto get_prepared(std::string_view pattern, prepared_response value,
        endpoint_metadata metadata = {}) -> router&;

    /**
     * @brief Registers a POST route whose body is delivered incrementally.
     */
    auto stream_post(std::string_view pattern, handler_fn fn,
        request_body_stream_options options = {},
        endpoint_metadata metadata = {}) -> router&;

    /**
     * @brief Registers a PUT route whose body is delivered incrementally.
     */
    auto stream_put(std::string_view pattern, handler_fn fn,
        request_body_stream_options options = {},
        endpoint_metadata metadata = {}) -> router&;

    /**
     * @brief Registers a PATCH route whose body is delivered incrementally.
     */
    auto stream_patch(std::string_view pattern, handler_fn fn,
        request_body_stream_options options = {},
        endpoint_metadata metadata = {}) -> router&;

    /**
     * @brief Registers a GET endpoint with a request-bound SSE stream.
     */
    auto sse_get(std::string_view pattern, sse_handler_fn fn,
        std::optional<sse_stream_options> options = std::nullopt,
        endpoint_metadata metadata = {}) -> router&;

    /**
     * @brief Registers a POST endpoint with a request-bound SSE stream.
     */
    auto sse_post(std::string_view pattern, sse_handler_fn fn,
        std::optional<sse_stream_options> options = std::nullopt,
        endpoint_metadata metadata = {}) -> router&;

    /**
     * @brief Sets the options inherited by subsequently registered SSE routes.
     */
    auto sse_defaults(sse_stream_options options) -> router&;
    [[nodiscard]] auto match(http_method method, std::string_view path) const
        -> std::optional<match_result>;
    [[nodiscard]] auto match(std::string_view method, std::string_view path) const
        -> std::optional<match_result>;

    /**
     * @brief Returns methods whose route pattern matches path.
     *
     * An empty result means the resource path is unknown. A non-empty result
     * after match() failed means the server must return 405 and emit these
     * methods in the Allow response header. Routes registered with any()
     * accept every method and therefore never appear here after a failed
     * match.
     */
    [[nodiscard]] auto allowed_methods(std::string_view path) const
        -> std::vector<http_method>;

    /**
     * @brief Returns every registered endpoint in registration order.
     *
     * Intended for API documentation and startup policy audits.
     */
    [[nodiscard]] auto endpoints() const
        -> std::vector<std::shared_ptr<const endpoint>>;

private:
    friend class server;

    struct route_entry
    {
        std::optional<http_method> method;
        std::vector<detail::segment> segments;
        std::string canonical_path;
        handler_fn handler;
        sync_handler_fn sync_handler;
        std::optional<request_body_stream_options> request_stream;
        std::shared_ptr<const prepared_response> prepared;
        detail::route_score score;
        std::uint64_t order = 0;
        std::shared_ptr<const endpoint> described;
    };

    struct borrowed_match_result
    {
        const route_entry* route{};
        route_params params;
    };

    auto add(http_method method, std::string_view pattern, handler_fn fn,
        endpoint_metadata metadata) -> router&;
    auto add_sync(std::optional<http_method> method, std::string_view pattern,
        sync_handler_fn fn, endpoint_metadata metadata) -> router&;
    auto add_sse(http_method method, std::string_view pattern,
        sse_handler_fn fn, std::optional<sse_stream_options> options,
        endpoint_metadata metadata) -> router&;
    auto add_route(std::optional<http_method> method, std::string_view pattern,
        handler_fn fn, endpoint_metadata metadata,
        std::optional<request_body_stream_options> request_stream = {},
        sync_handler_fn sync_handler = {},
        std::shared_ptr<const prepared_response> prepared = {}) -> router&;
    [[nodiscard]] auto find_exact(http_method method,
        std::string_view canonical_path) const
        -> const route_entry*;
    [[nodiscard]] auto match_borrowed(http_method method,
        std::string_view path) const -> std::optional<borrowed_match_result>;
    [[nodiscard]] auto match_borrowed(std::string_view method,
        std::string_view path) const -> std::optional<borrowed_match_result>;
    [[nodiscard]] auto is_sync_non_stream(std::string_view method,
        std::string_view path) const noexcept -> bool;
    static auto try_match(const std::vector<detail::segment>& segs,
        const std::vector<std::string_view>& parts,
        route_params& out) -> bool;
    std::vector<route_entry> entries_;
    unmatched_handler_fn unmatched_;
    sse_stream_options sse_defaults_{};
    std::vector<std::size_t> static_exact_indices_;

    /// Transparent string hashing so a request path can be looked up as a
    /// view, without building a key string per request.
    struct path_hash
    {
        using is_transparent = void;

        [[nodiscard]] auto operator()(std::string_view value) const noexcept -> std::size_t
        {
            return std::hash<std::string_view>{}(value);
        }
    };

    static constexpr auto exact_method_count =
        static_cast<std::size_t>(http_method::PATCH) + 1U;
    static constexpr auto no_route_index =
        std::numeric_limits<std::size_t>::max();

    struct exact_route_bucket
    {
        std::array<std::size_t, exact_method_count> methods{};
        std::size_t any = no_route_index;

        exact_route_bucket() noexcept
        {
            methods.fill(no_route_index);
        }
    };

    /// Static routes need one path hash and one array lookup. The wildcard
    /// slot preserves `any()` fallback without scanning a candidate vector.
    std::unordered_map<std::string, exact_route_bucket, path_hash,
        std::equal_to<>>
        exact_index_;

    struct literal_bucket_view
    {
        std::optional<http_method> method;
        std::string_view first;
    };

    struct literal_bucket_key
    {
        std::optional<http_method> method;
        std::string first;
    };

    struct literal_bucket_hash
    {
        using is_transparent = void;
        [[nodiscard]] auto operator()(const literal_bucket_key& key) const noexcept
            -> std::size_t;
        [[nodiscard]] auto operator()(literal_bucket_view key) const noexcept
            -> std::size_t;
    };

    struct literal_bucket_equal
    {
        using is_transparent = void;
        [[nodiscard]] auto operator()(const literal_bucket_key& left,
            const literal_bucket_key& right) const noexcept -> bool;
        [[nodiscard]] auto operator()(const literal_bucket_key& left,
            literal_bucket_view right) const noexcept -> bool;
        [[nodiscard]] auto operator()(literal_bucket_view left,
            const literal_bucket_key& right) const noexcept -> bool;
    };

    std::unordered_map<literal_bucket_key, std::vector<std::size_t>,
        literal_bucket_hash, literal_bucket_equal>
        first_literal_index_;
    std::vector<std::size_t> generic_indices_;
    std::uint64_t next_order_ = 0;
};
} // namespace cnetmod::http
