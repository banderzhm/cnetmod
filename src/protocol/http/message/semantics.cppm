module;

#include <cnetmod/config.hpp>

export module cnetmod.protocol.http.semantics;

import std;
import cnetmod.core.buffer;
import cnetmod.coro.task;
import cnetmod.coro.cancel;
import cnetmod.coro.channel;
import cnetmod.utils.flat_map;

namespace cnetmod::http {

/// Infer the response media type for a file extension. The extension may
/// include its leading dot.
export auto guess_mime_type(std::string_view extension) noexcept
    -> std::string_view;

/// Return whether an Accept-Encoding field permits `encoding`. Matching is
/// ASCII case-insensitive and an explicit q=0 disables the coding.
export auto accepts_content_encoding(std::string_view header,
    std::string_view encoding) noexcept -> bool;

// =============================================================================
// Request Body Streaming
// =============================================================================

export using request_body_chunk = byte_buffer;

/**
 * @brief Defines the protocol-independent bounds of a request body stream.
 *
 * Every HTTP transport applies the same cumulative byte limit and bounded
 * channel capacity so handlers observe identical back-pressure semantics.
 */
export struct request_body_stream_options
{
    std::size_t max_bytes = 32U * 1024U * 1024U;
    std::size_t chunk_capacity = 16;
};

export class request_body_stream
{
public:
    using consumption_observer = std::function<void(std::size_t)>;
    explicit request_body_stream(std::size_t chunk_capacity = 1024,
        std::size_t max_bytes = std::numeric_limits<std::size_t>::max());

    [[nodiscard]] auto receive() -> task<std::optional<request_body_chunk>>;

    /// Push one chunk with back-pressure. The producer suspends while the
    /// bounded stream is full and returns false after the consumer closes it.
    [[nodiscard]] auto send(request_body_chunk chunk) -> task<bool>;

    [[nodiscard]] auto try_receive() -> std::optional<request_body_chunk>;

    [[nodiscard]] auto push(request_body_chunk chunk) -> bool;

    void close() noexcept;

    /**
     * @brief Closes the stream and preserves the transport failure category.
     */
    void fail(std::error_code error) noexcept;

    [[nodiscard]] auto is_closed() const noexcept -> bool;

    /**
     * @brief Returns the cumulative number of accepted payload bytes.
     */
    [[nodiscard]] auto received_bytes() const noexcept -> std::size_t;

    /**
     * @brief Returns the terminal stream error, if one occurred.
     */
    [[nodiscard]] auto error() const noexcept -> std::error_code;

    /**
     * @brief Observes bytes after the consumer removes them from the stream.
     *
     * HTTP/2 uses this signal to return flow-control credit only for data the
     * application actually consumed.
     */
    void observe_consumption(consumption_observer observer);

    /**
     * @brief Narrows the cumulative limit before route body consumption.
     */
    void constrain_limit(std::size_t max_bytes) noexcept;

private:
    [[nodiscard]] auto can_accept(std::size_t bytes) noexcept -> bool;
    cnetmod::channel<request_body_chunk> chunks_;
    std::size_t max_bytes_;
    std::size_t received_bytes_{};
    std::error_code error_{};
    consumption_observer consumption_observer_;
};

/// Pull-based client request body producer.
///
/// The transport asks for the next chunk only after the previous chunk has
/// been accepted by the socket/stream.  This gives callers natural
/// back-pressure without requiring a protocol-specific send loop.  A null
/// optional marks EOF.  The supplied token is the request token and must be
/// checked by producers that perform their own asynchronous work.
export using request_body_reader =
    std::function<task<std::optional<request_body_chunk>>(cancel_token&)>;

export class request_body_source
{
public:
    /// While producing a request chunk, an interactive HTTP/2 producer may
    /// pull response DATA. The reference is valid only during that invocation.
    using pull_result = std::expected<std::optional<std::string>, std::error_code>;
    using response_pull = std::function<task<pull_result>()>;
    using duplex_reader = std::function<task<std::optional<request_body_chunk>>(
        cancel_token&, const response_pull&)>;
    duplex_reader duplex;

    /// Evaluated by HTTP/2 only after the final response chunk, before END_STREAM.
    using trailer_fields = std::vector<std::pair<std::string, std::string>>;
    std::function<trailer_fields()> final_trailers;

    request_body_source(request_body_reader reader,
        std::optional<std::uint64_t> content_length = std::nullopt)
        : reader_(std::move(reader)), content_length_(content_length) {}

    [[nodiscard]] auto next(cancel_token& token)
        -> task<std::optional<request_body_chunk>>
    {
        if (!reader_ || token.is_cancelled())
            co_return std::nullopt;
        co_return co_await reader_(token);
    }

    [[nodiscard]] auto content_length() const noexcept
        -> std::optional<std::uint64_t>
    {
        return content_length_;
    }

private:
    request_body_reader reader_;
    std::optional<std::uint64_t> content_length_;
};

/// Response bodies use the same pull/back-pressure contract as request bodies.
/// The alias keeps the implementation unified while making response APIs
/// self-documenting.
export using response_body_source = request_body_source;

// =============================================================================
// HTTP Method
// =============================================================================

// Emit both conversions from the same wire names while keeping the parser's
// comparisons in the existing order. DELETE is a Windows macro.
#define CNETMOD_HTTP_METHODS(X) \
    X(GET, "GET")              \
    X(HEAD, "HEAD")            \
    X(POST, "POST")            \
    X(PUT, "PUT")              \
    X(DELETE_, "DELETE")       \
    X(CONNECT, "CONNECT")      \
    X(OPTIONS, "OPTIONS")      \
    X(TRACE, "TRACE")          \
    X(PATCH, "PATCH")

export enum class http_method
{
#define CNETMOD_HTTP_METHOD_ENUM(method, wire) method,
    CNETMOD_HTTP_METHODS(CNETMOD_HTTP_METHOD_ENUM)
#undef CNETMOD_HTTP_METHOD_ENUM
};

export constexpr auto method_to_string(http_method m) noexcept
    -> std::string_view
{
    switch (m)
    {
#define CNETMOD_HTTP_METHOD_NAME(method, wire) case http_method::method: return wire;
    CNETMOD_HTTP_METHODS(CNETMOD_HTTP_METHOD_NAME)
#undef CNETMOD_HTTP_METHOD_NAME
    default:
        return "UNKNOWN";
    }
}

export constexpr auto string_to_method(std::string_view s) noexcept
    -> std::optional<http_method>
{
#define CNETMOD_HTTP_METHOD_PARSE(method, wire) if (s == wire) return http_method::method;
    CNETMOD_HTTP_METHODS(CNETMOD_HTTP_METHOD_PARSE)
#undef CNETMOD_HTTP_METHOD_PARSE
    return std::nullopt;
}

#undef CNETMOD_HTTP_METHODS

// =============================================================================
// HTTP Version
// =============================================================================

export enum class http_version
{
    http_1_0,
    http_1_1,
    http_2, // HTTP/2 (RFC 9113)
    http_3, // HTTP/3 (RFC 9114)
};

export constexpr auto version_to_string(http_version v) noexcept
    -> std::string_view
{
    switch (v)
    {
    case http_version::http_1_0:
        return "HTTP/1.0";
    case http_version::http_1_1:
        return "HTTP/1.1";
    case http_version::http_2:
        return "HTTP/2";
    case http_version::http_3:
        return "HTTP/3";
    default:
        return "HTTP/1.1";
    }
}

export constexpr auto string_to_version(std::string_view s) noexcept
    -> std::optional<http_version>
{
    if (s == "HTTP/1.0")
        return http_version::http_1_0;
    if (s == "HTTP/1.1")
        return http_version::http_1_1;
    if (s == "HTTP/2" || s == "h2")
        return http_version::http_2;
    if (s == "HTTP/3" || s == "h3")
        return http_version::http_3;
    return std::nullopt;
}

// =============================================================================
// HTTP Status Code
// =============================================================================

export namespace status {
    // 1xx
    inline constexpr int continue_ = 100;
    inline constexpr int switching_protocols = 101;
    inline constexpr int processing = 102;
    inline constexpr int early_hints = 103;

    // 2xx
    inline constexpr int ok = 200;
    inline constexpr int created = 201;
    inline constexpr int accepted = 202;
    inline constexpr int non_authoritative_information = 203;
    inline constexpr int no_content = 204;
    inline constexpr int reset_content = 205;
    inline constexpr int partial_content = 206;
    inline constexpr int multi_status = 207;
    inline constexpr int already_reported = 208;
    inline constexpr int im_used = 226;

    // 3xx
    inline constexpr int multiple_choices = 300;
    inline constexpr int moved_permanently = 301;
    inline constexpr int found = 302;
    inline constexpr int see_other = 303;
    inline constexpr int not_modified = 304;
    inline constexpr int use_proxy = 305;
    inline constexpr int unused = 306;
    inline constexpr int temporary_redirect = 307;
    inline constexpr int permanent_redirect = 308;

    // 4xx
    inline constexpr int bad_request = 400;
    inline constexpr int unauthorized = 401;
    inline constexpr int payment_required = 402;
    inline constexpr int forbidden = 403;
    inline constexpr int not_found = 404;
    inline constexpr int method_not_allowed = 405;
    inline constexpr int not_acceptable = 406;
    inline constexpr int proxy_authentication_required = 407;
    inline constexpr int request_timeout = 408;
    inline constexpr int conflict = 409;
    inline constexpr int gone = 410;
    inline constexpr int length_required = 411;
    inline constexpr int precondition_failed = 412;
    inline constexpr int payload_too_large = 413;
    inline constexpr int uri_too_long = 414;
    inline constexpr int unsupported_media_type = 415;
    inline constexpr int range_not_satisfiable = 416;
    inline constexpr int expectation_failed = 417;
    inline constexpr int im_a_teapot = 418;
    inline constexpr int misdirected_request = 421;
    inline constexpr int unprocessable_content = 422;
    inline constexpr int locked = 423;
    inline constexpr int failed_dependency = 424;
    inline constexpr int too_early = 425;
    inline constexpr int upgrade_required = 426;
    inline constexpr int precondition_required = 428;
    inline constexpr int too_many_requests = 429;
    inline constexpr int request_header_fields_too_large = 431;
    inline constexpr int unavailable_for_legal_reasons = 451;

    // 5xx
    inline constexpr int internal_server_error = 500;
    inline constexpr int not_implemented = 501;
    inline constexpr int bad_gateway = 502;
    inline constexpr int service_unavailable = 503;
    inline constexpr int gateway_timeout = 504;
    inline constexpr int http_version_not_supported = 505;
    inline constexpr int variant_also_negotiates = 506;
    inline constexpr int insufficient_storage = 507;
    inline constexpr int loop_detected = 508;
    inline constexpr int not_extended = 510;
    inline constexpr int network_authentication_required = 511;
} // namespace status

export constexpr auto status_reason(int code) noexcept -> std::string_view
{
    switch (code)
    {
    case 100:
        return "Continue";
    case 101:
        return "Switching Protocols";
    case 102:
        return "Processing";
    case 103:
        return "Early Hints";
    case 200:
        return "OK";
    case 201:
        return "Created";
    case 202:
        return "Accepted";
    case 203:
        return "Non-Authoritative Information";
    case 204:
        return "No Content";
    case 205:
        return "Reset Content";
    case 206:
        return "Partial Content";
    case 207:
        return "Multi-Status";
    case 208:
        return "Already Reported";
    case 226:
        return "IM Used";
    case 300:
        return "Multiple Choices";
    case 301:
        return "Moved Permanently";
    case 302:
        return "Found";
    case 303:
        return "See Other";
    case 304:
        return "Not Modified";
    case 305:
        return "Use Proxy";
    case 306:
        return "(Unused)";
    case 307:
        return "Temporary Redirect";
    case 308:
        return "Permanent Redirect";
    case 400:
        return "Bad Request";
    case 401:
        return "Unauthorized";
    case 402:
        return "Payment Required";
    case 403:
        return "Forbidden";
    case 404:
        return "Not Found";
    case 405:
        return "Method Not Allowed";
    case 406:
        return "Not Acceptable";
    case 407:
        return "Proxy Authentication Required";
    case 408:
        return "Request Timeout";
    case 409:
        return "Conflict";
    case 410:
        return "Gone";
    case 411:
        return "Length Required";
    case 412:
        return "Precondition Failed";
    case 413:
        return "Payload Too Large";
    case 414:
        return "URI Too Long";
    case 415:
        return "Unsupported Media Type";
    case 416:
        return "Range Not Satisfiable";
    case 417:
        return "Expectation Failed";
    case 418:
        return "I'm a teapot";
    case 421:
        return "Misdirected Request";
    case 422:
        return "Unprocessable Content";
    case 423:
        return "Locked";
    case 424:
        return "Failed Dependency";
    case 425:
        return "Too Early";
    case 426:
        return "Upgrade Required";
    case 428:
        return "Precondition Required";
    case 429:
        return "Too Many Requests";
    case 431:
        return "Request Header Fields Too Large";
    case 451:
        return "Unavailable For Legal Reasons";
    case 500:
        return "Internal Server Error";
    case 501:
        return "Not Implemented";
    case 502:
        return "Bad Gateway";
    case 503:
        return "Service Unavailable";
    case 504:
        return "Gateway Timeout";
    case 505:
        return "HTTP Version Not Supported";
    case 506:
        return "Variant Also Negotiates";
    case 507:
        return "Insufficient Storage";
    case 508:
        return "Loop Detected";
    case 510:
        return "Not Extended";
    case 511:
        return "Network Authentication Required";
    default:
        return "Unknown";
    }
}

// =============================================================================
// Case-Insensitive Header Map
// =============================================================================

export struct case_insensitive_less
{
    auto operator()(std::string_view a, std::string_view b) const noexcept
        -> bool;
};

export using header_map =
    cnetmod::flat_map<std::string, std::string, case_insensitive_less>;

/// A complete, self-contained HPACK header block for one fixed status and
/// field set.  It is encoded without dynamic-table references, so a cached
/// block can be replayed verbatim on any connection.
export struct preencoded_header_block
{
    int status{};
    std::vector<std::byte> block;
};

/// Zero-atomic worker-local lifetime lease for borrowed response storage.
///
/// Transports and response builders hold this RAII handle instead of a
/// cross-core std::shared_ptr when the backing immutable slab is pinned by the
/// current io_context worker thread. Copying is explicit via clone() so every
/// retain/release stays a plain non-atomic counter update on thread-local L1.
export struct borrowed_lease
{
    using callback_fn = void (*)(void*) noexcept;

    void* owner{nullptr};
    callback_fn retain_fn{nullptr};
    callback_fn release_fn{nullptr};

    constexpr borrowed_lease() noexcept = default;
    constexpr borrowed_lease(
        void* owner_ptr, callback_fn retain, callback_fn release) noexcept
        : owner(owner_ptr), retain_fn(retain), release_fn(release)
    {
    }
    borrowed_lease(const borrowed_lease& other) noexcept
        : owner(other.owner), retain_fn(other.retain_fn), release_fn(other.release_fn)
    {
        if (retain_fn)
            retain_fn(owner);
    }
    auto operator=(const borrowed_lease& other) noexcept -> borrowed_lease&
    {
        if (this != &other)
        {
            reset();
            owner = other.owner;
            retain_fn = other.retain_fn;
            release_fn = other.release_fn;
            if (retain_fn)
                retain_fn(owner);
        }
        return *this;
    }
    constexpr borrowed_lease(borrowed_lease&& other) noexcept
        : owner(std::exchange(other.owner, nullptr)),
          retain_fn(std::exchange(other.retain_fn, nullptr)),
          release_fn(std::exchange(other.release_fn, nullptr))
    {
    }
    auto operator=(borrowed_lease&& other) noexcept -> borrowed_lease&
    {
        if (this != &other)
        {
            reset();
            owner = std::exchange(other.owner, nullptr);
            retain_fn = std::exchange(other.retain_fn, nullptr);
            release_fn = std::exchange(other.release_fn, nullptr);
        }
        return *this;
    }
    ~borrowed_lease() noexcept { reset(); }

    void reset() noexcept
    {
        if (release_fn)
        {
            release_fn(owner);
            owner = nullptr;
            retain_fn = nullptr;
            release_fn = nullptr;
        }
    }

    [[nodiscard]] auto clone() const noexcept -> borrowed_lease
    {
        if (!retain_fn)
            return {};
        retain_fn(owner);
        return borrowed_lease{owner, retain_fn, release_fn};
    }

    [[nodiscard]] explicit operator bool() const noexcept
    {
        return release_fn != nullptr;
    }
};

/// Non-owning request header used by protocol adapters. The referenced bytes
/// must outlive request_context; headers() materializes ownership only when a
/// caller explicitly asks for the complete map.
export struct request_header_view
{
    std::string_view name;
    std::string_view value;
};

/// Owning compact request headers for a protocol-upgraded connection.
///
/// HTTP/1 transfers its contiguous request-head storage into this object after
/// the route and middleware chain have completed. Individual fields stay as
/// offsets and the owning map is built only if a consumer asks for all headers.
export class request_header_snapshot
{
public:
    struct field
    {
        std::size_t name_offset{};
        std::size_t name_size{};
        std::size_t value_offset{};
        std::size_t value_size{};
    };

    request_header_snapshot() = default;
    request_header_snapshot(header_map headers);
    request_header_snapshot(std::string storage, std::vector<field> fields);

    [[nodiscard]] static auto from_views(
        std::span<const request_header_view> headers)
        -> request_header_snapshot;
    [[nodiscard]] auto get(std::string_view name) const -> std::string_view;
    [[nodiscard]] auto headers() const -> const header_map&;
    [[nodiscard]] auto empty() const noexcept -> bool;

private:
    [[nodiscard]] auto name(const field& value) const noexcept
        -> std::string_view;
    [[nodiscard]] auto value(const field& item) const noexcept
        -> std::string_view;
    void materialize() const;

    std::string storage_;
    std::vector<field> fields_;
    mutable header_map headers_;
    mutable bool materialized_{};
};

// =============================================================================
// Simple URL Structure
// =============================================================================

export struct url
{
    std::string scheme; // "http", "https", "ws", "wss"
    std::string host;
    std::uint16_t port = 0;
    std::string path;     // With leading '/'
    std::string query;    // Without '?'
    std::string fragment; // Without '#'

    /// Parse URL string
    [[nodiscard]] static auto parse(std::string_view input)
        -> std::expected<url, std::string>;
};

export auto format_authority_host(std::string_view host) -> std::string;

export auto format_authority(std::string_view host, std::uint16_t port,
    bool use_ssl) -> std::string;

// =============================================================================
// HTTP Limit Constants
// =============================================================================

export inline constexpr std::size_t max_header_size = 16 * 1024;      // 16 KB
export inline constexpr std::size_t max_body_size = 32 * 1024 * 1024; // 32 MB

// =============================================================================
// HTTP Error Codes
// =============================================================================

export enum class http_errc
{
    success = 0,
    invalid_method,
    invalid_uri,
    invalid_version,
    invalid_status_line,
    invalid_header,
    header_too_large,
    body_too_large,
    incomplete_message,
    need_more_data,
    invalid_chunk,
    invalid_multipart,
    missing_boundary,
    invalid_content_disposition,
    unsupported_encoding,
    invalid_url_encoding,
};

namespace detail {
    auto http_category_instance() -> const std::error_category&;
}

export auto make_error_code(http_errc e) noexcept -> std::error_code;

} // namespace cnetmod::http

template <>
struct std::is_error_code_enum<cnetmod::http::http_errc> : std::true_type
{
};
