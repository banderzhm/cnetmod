module;

#include <cnetmod/config.hpp>

export module cnetmod.protocol.grpc.server;

import std;

import cnetmod.protocol.http;
import cnetmod.protocol.http.v2.session;
import cnetmod.coro.task;
import cnetmod.coro.generator;
import cnetmod.protocol.grpc.types;
import cnetmod.protocol.grpc.streaming;
import cnetmod.protocol.grpc.governance.server_policy;

namespace cnetmod::grpc {

export using unary_handler =
    std::function<task<std::expected<byte_buffer, status>>(
        std::span<const std::byte>, const call_context&)>;

export using sync_unary_handler =
    std::function<std::expected<byte_buffer, status>(
        std::span<const std::byte>, const call_context&)>;

export using sync_payload_handler =
    std::function<std::expected<byte_buffer, status>(std::span<const std::byte>)>;

export using streaming_handler =
    std::function<task<std::expected<std::vector<byte_buffer>, status>>(
        std::span<const byte_buffer>, const call_context&)>;

export using server_streaming_handler =
    std::function<task<std::expected<std::vector<byte_buffer>, status>>(
        std::span<const std::byte>, const call_context&)>;

export using client_stream_handler = std::function<task<std::expected<byte_buffer, status>>(
    stream_reader&, const call_context&)>;
export using server_response_handler = std::function<response_stream(
    std::span<const std::byte>, const call_context&)>;

export using server_interceptor =
    std::function<std::expected<void, status>(const call_context&)>;

export struct server_options
{
    std::size_t max_receive_message_bytes = default_max_message_bytes;
    std::size_t max_send_message_bytes = default_max_message_bytes;
    std::size_t max_metadata_bytes = default_max_metadata_bytes;
    bool accept_gzip = true;
    bool accept_zstd = true;
    bool accept_brotli = true;
    compression_algorithm default_response_compression = compression_algorithm::identity;
    std::vector<server_interceptor> interceptors;
    std::shared_ptr<governance::server_policy> governance;
};

export class service_router
{
public:
    service_router() = default;
    explicit service_router(server_options options);

    void set_options(server_options options);
    [[nodiscard]] auto options() const noexcept -> const server_options&;

    void add_unary(std::string service, std::string method, unary_handler handler);
    void add_unary_sync(std::string service, std::string method, sync_unary_handler handler);
    void add_unary_sync(std::string service, std::string method, sync_payload_handler handler);
    void add_client_streaming(std::string service, std::string method, streaming_handler handler);
    void add_server_streaming(std::string service, std::string method, server_streaming_handler handler);
    void add_bidi_streaming(std::string service, std::string method, streaming_handler handler);

    void add_client_streaming(std::string service, std::string method, client_stream_handler handler);
    void add_server_streaming(std::string service, std::string method, server_response_handler handler);
    void add_bidi_streaming(std::string service, std::string method, duplex_handler handler);
    void mount_streaming(http::router& routes) const { mount_duplex(routes); }

    /// Pull one response at a time, independently of request half-close.
    void add_duplex(std::string service, std::string method, duplex_handler handler);
    /// Mount exact POST paths before the ordinary buffered fallback route.
    void mount_duplex(http::router& routes) const;

    [[nodiscard]] auto make_http_handler() const -> http::handler_fn;
    /// Adapter for buffered HTTP routes containing synchronous unary methods.
    /// The same validation, codecs, interceptors and governance remain active.
    [[nodiscard]] auto make_http_sync_handler() const -> http::sync_handler_fn;
    [[nodiscard]] auto make_h2_sync_handler() const -> http::v2::sync_server_handler;
    [[nodiscard]] auto make_h2_request_filter() const -> http::v2::buffered_request_filter;

private:
    struct method_entry
    {
        call_kind kind = call_kind::unary;
        unary_handler unary;
        sync_unary_handler sync_unary;
        sync_payload_handler sync_payload;
        streaming_handler streaming;
        server_streaming_handler server_streaming;
        duplex_handler duplex;
    };

    [[nodiscard]] auto find(std::string_view path) const -> const method_entry*;
    struct sync_request;
    struct sync_reply;
    void dispatch_sync(http::request_context& ctx, const method_entry* method) const;
    auto invoke_sync(sync_request& ctx, const method_entry* method) const -> sync_reply;
    static auto format_sync_reply(sync_reply reply) -> http::response;
    [[nodiscard]] static auto key(std::string_view service, std::string_view method) -> std::string;

    std::map<std::string, method_entry, std::less<>> methods_;
    server_options options_;
};

export [[nodiscard]] auto make_status_response(status st, std::span<const std::byte> payload = {})
    -> http::response;

export [[nodiscard]] auto make_unary_http_handler(unary_handler handler)
    -> http::handler_fn;

} // namespace cnetmod::grpc
