module;

#include <cnetmod/config.hpp>

export module cnetmod.protocol.websocket:server;

import std; // server API declarations
import :types;
import :frame;
import :handshake;
import :connection;
import cnetmod.protocol.http.semantics;
import cnetmod.core.error;
import cnetmod.core.buffer;
import cnetmod.core.socket;
import cnetmod.core.address;
import cnetmod.io.io_context;
import cnetmod.coro.task;
import cnetmod.coro.spawn;
import cnetmod.coro.cancel;
import cnetmod.coro.wait_group;
import cnetmod.executor.async_op;
import cnetmod.executor.pool;
import cnetmod.protocol.tcp;

#ifdef CNETMOD_HAS_SSL
import cnetmod.core.ssl;
#endif

namespace cnetmod::ws {
// =============================================================================
// Route Segment Parsing
// =============================================================================

namespace detail {
    enum class seg_kind
    {
        exact,
        param,
        wildcard
    };

    struct seg
    {
        seg_kind kind;
        std::string value;
    };

    auto parse_ws_pattern(std::string_view pattern) -> std::vector<seg>;
    auto split_ws_path(std::string_view path) -> std::vector<std::string_view>;

    struct ws_route_params
    {
        std::unordered_map<std::string, std::string> named;
        std::string wildcard;

        [[nodiscard]] auto get(std::string_view key) const noexcept
            -> std::string_view;
    };

    auto try_ws_match(const std::vector<seg>& segs,
        const std::vector<std::string_view>& parts,
        ws_route_params& out) -> bool;
} // namespace detail

// =============================================================================
// ws_context — WebSocket Connection Context
// =============================================================================

export class ws_context
{
public:
    ws_context(connection& conn, std::string path,
        http::request_header_snapshot headers, std::string query,
        detail::ws_route_params params);

    [[nodiscard]] auto path() const noexcept -> std::string_view;
    [[nodiscard]] auto query_string() const noexcept -> std::string_view;
    [[nodiscard]] auto headers() const -> const http::header_map&;

    [[nodiscard]] auto get_header(std::string_view key) const -> std::string_view;

    [[nodiscard]] auto param(std::string_view name) const noexcept
        -> std::string_view;

    // --- Message Send/Receive ---

    auto send_text(std::string_view text)
        -> task<std::expected<void, std::error_code>>;

    auto send_binary(std::span<const std::byte> data)
        -> task<std::expected<void, std::error_code>>;

    auto recv() -> task<std::expected<ws_message, std::error_code>>;

    auto close(std::uint16_t code = close_code::normal,
        std::string_view reason = "")
        -> task<std::expected<void, std::error_code>>;

    [[nodiscard]] auto is_open() const noexcept -> bool;
    [[nodiscard]] auto raw_connection() noexcept -> connection&;

private:
    connection& conn_;
    std::string path_;
    http::request_header_snapshot headers_;
    std::string query_;
    detail::ws_route_params params_;
};

export using ws_handler_fn = std::function<task<void>(ws_context&)>;

/**
 * @brief Accept WebSocket on a route owned by an HTTP server.
 *
 * This keeps HTTP/1.1, h2c/gRPC and WebSocket on one cleartext listener. The
 * HTTP server completes the 101 response and transfers the connection without
 * losing a frame already received with the handshake.
 */
export auto accept_upgrade(http::request_context& request,
    ws_handler_fn handler, std::string_view subprotocol = {})
    -> std::expected<void, std::error_code>;

/**
 * @brief Lightweight WebSocket upgrade for message-loop handlers that do not
 * need a copied HTTP header snapshot, path, query, or route parameters.
 * Runs async_process_messages() directly on the upgraded connection.
 */
export auto accept_message_upgrade(http::request_context& request,
    message_handler_fn handler, std::string_view subprotocol = {})
    -> std::expected<void, std::error_code>;

namespace detail {
    auto make_fast_ws_stream(message_handler_fn handler)
        -> http::upgraded_stream_ops;
}

// =============================================================================
// ws::server
// =============================================================================

export class server
{
public:
    /// Single-threaded mode
    explicit server(io_context& ctx);

    /// Multi-core mode: accept on sctx.accept_io(), connections dispatched to
    /// worker io_context
    explicit server(server_context& sctx);

#ifdef CNETMOD_HAS_SSL
    void set_ssl_context(ssl_context& ssl_ctx);
#endif

    auto listen(std::string_view host, std::uint16_t port,
        socket_options opts = {.reuse_address = true, .no_delay = true})
        -> std::expected<void, std::error_code>;

    void on(std::string_view pattern, ws_handler_fn handler);

    auto run() -> task<void>;

    void stop();

private:
    struct route_entry
    {
        std::vector<detail::seg> segments;
        ws_handler_fn handler;
    };

    struct accepted_connection
    {
        const route_entry* route = nullptr;
        std::optional<ws_context> context;
    };

    auto handle_connection(socket client, io_context& io) -> task<void>;
    auto run_accept_shard(std::size_t index, async_wait_group& completed) -> task<void>;
    auto accept_connection(socket client, connection& conn, io_context& io)
        -> task<accepted_connection>;

    io_context& ctx_;
    server_context* sctx_ = nullptr; // Multi-core mode when non-null
    std::unique_ptr<tcp::acceptor> acc_;
    std::vector<std::unique_ptr<tcp::acceptor>> worker_acceptors_;
    std::vector<std::shared_ptr<cancel_token>> worker_cancellations_;
    std::shared_ptr<cancel_token> accept_cancellation_ = std::make_shared<cancel_token>();
    std::vector<route_entry> routes_;
    std::atomic<bool> running_{false};
#ifdef CNETMOD_HAS_SSL
    ssl_context* ssl_ctx_ = nullptr;
#endif
};
} // namespace cnetmod::ws
