module cnetmod.protocol.websocket; // implementation unit
import :handshake;
import :sha1;
import :base64;

namespace cnetmod::ws {
namespace {
    constexpr std::string_view ws_guid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

    constexpr auto to_lower_ascii(char c) noexcept -> char
    {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
    }

    auto iequals_ascii(std::string_view a, std::string_view b) noexcept -> bool
    {
        if (a.size() != b.size())
            return false;
        for (std::size_t i = 0; i < a.size(); ++i)
            if (to_lower_ascii(a[i]) != to_lower_ascii(b[i]))
                return false;
        return true;
    }

    auto icontains_ascii(std::string_view haystack, std::string_view needle) noexcept
        -> bool
    {
        if (needle.empty())
            return true;
        if (haystack.size() < needle.size())
            return false;
        const auto limit = haystack.size() - needle.size();
        for (std::size_t i = 0; i <= limit; ++i)
        {
            std::size_t j = 0;
            while (j < needle.size() &&
                to_lower_ascii(haystack[i + j]) == to_lower_ascii(needle[j]))
                ++j;
            if (j == needle.size())
                return true;
        }
        return false;
    }
} // namespace

auto generate_sec_key() -> std::string
{
    std::array<std::byte, 16> raw{};
    static thread_local std::mt19937 rng{std::random_device{}()};
    std::uniform_int_distribution<unsigned> dist(0, 255);
    for (auto& byte : raw)
        byte = static_cast<std::byte>(dist(rng));
    return detail::base64_encode(raw);
}

auto compute_accept_key(std::string_view sec_key) -> std::string
{
    if (sec_key.size() <= 32U)
    {
        // RFC 6455 accept key is a pure deterministic function of sec_key.
        // Fast thread-local 1-entry memoization avoids repeated SHA-1 + Base64
        // when clients reuse a key across short-lived upgrades.
        thread_local std::array<char, 32U> cached_key{};
        thread_local std::size_t cached_key_len = 0U;
        thread_local std::string cached_accept;
        if (cached_key_len == sec_key.size() && cached_key_len != 0U &&
            std::memcmp(cached_key.data(), sec_key.data(), cached_key_len) == 0)
            return cached_accept;

        char stack_buf[32U + ws_guid.size()];
        std::memcpy(stack_buf, sec_key.data(), sec_key.size());
        std::memcpy(stack_buf + sec_key.size(), ws_guid.data(), ws_guid.size());
        auto result = detail::base64_encode(
            detail::sha1(std::string_view{stack_buf, sec_key.size() + ws_guid.size()}));
        std::memcpy(cached_key.data(), sec_key.data(), sec_key.size());
        cached_key_len = sec_key.size();
        cached_accept = result;
        return result;
    }
    std::string input;
    input.reserve(sec_key.size() + ws_guid.size());
    input += sec_key;
    input += ws_guid;
    return detail::base64_encode(detail::sha1(input));
}

auto build_upgrade_request(std::string_view host, std::string_view path,
    std::string_view sec_key,
    std::string_view subprotocol,
    std::string_view origin) -> http::request
{
    http::request req(http::http_method::GET, path);
    req.set_header("Host", host);
    req.set_header("Upgrade", "websocket");
    req.set_header("Connection", "Upgrade");
    req.set_header("Sec-WebSocket-Key", sec_key);
    req.set_header("Sec-WebSocket-Version", "13");
    if (!subprotocol.empty())
        req.set_header("Sec-WebSocket-Protocol", subprotocol);
    if (!origin.empty())
        req.set_header("Origin", origin);
    return req;
}

auto validate_upgrade_response(const http::response_parser& resp,
    std::string_view expected_accept)
    -> std::expected<void, std::error_code>
{
    if (resp.status_code() != 101 ||
        !iequals_ascii(resp.get_header("Upgrade"), "websocket") ||
        !icontains_ascii(resp.get_header("Connection"), "upgrade") ||
        resp.get_header("Sec-WebSocket-Accept") != expected_accept)
        return std::unexpected(make_error_code(ws_errc::handshake_failed));
    return {};
}

auto validate_upgrade_request(const http::request_parser& req)
    -> std::expected<std::string, std::error_code>
{
    const auto sec_key = req.get_header("Sec-WebSocket-Key");
    if (req.method() != "GET" || req.version() != http::http_version::http_1_1 ||
        !iequals_ascii(req.get_header("Upgrade"), "websocket") ||
        !icontains_ascii(req.get_header("Connection"), "upgrade") ||
        sec_key.empty() ||
        req.get_header("Sec-WebSocket-Version") != "13")
        return std::unexpected(make_error_code(ws_errc::handshake_failed));
    return compute_accept_key(sec_key);
}

auto validate_upgrade_request(const http::request_context& req)
    -> std::expected<std::string, std::error_code>
{
    std::array<char, 28> buf{};
    auto r = detail::validate_upgrade_request_into(req, buf);
    if (!r)
        return std::unexpected(r.error());
    return std::string(*r);
}

namespace detail {
auto validate_upgrade_request_into(const http::request_context& req,
    std::array<char, 28>& out_accept) noexcept
    -> std::expected<std::string_view, std::error_code>
{
    if (!req.can_upgrade_connection())
        return std::unexpected(
            std::make_error_code(std::errc::operation_not_supported));
    const auto sec_key = req.get_header("Sec-WebSocket-Key");
    if (req.method() != "GET" ||
        !iequals_ascii(req.get_header("Upgrade"), "websocket") ||
        !icontains_ascii(req.get_header("Connection"), "upgrade") ||
        sec_key.empty() ||
        req.get_header("Sec-WebSocket-Version") != "13")
        return std::unexpected(make_error_code(ws_errc::handshake_failed));
    if (sec_key.size() <= 32U)
    {
        thread_local std::array<char, 32U> cached_key{};
        thread_local std::size_t cached_key_len = 0U;
        thread_local std::array<char, 28U> cached_accept{};
        if (cached_key_len == sec_key.size() && cached_key_len != 0U &&
            std::memcmp(cached_key.data(), sec_key.data(), cached_key_len) == 0)
        {
            out_accept = cached_accept;
            return std::string_view{out_accept.data(), out_accept.size()};
        }
        char stack_buf[32U + ws_guid.size()];
        std::memcpy(stack_buf, sec_key.data(), sec_key.size());
        std::memcpy(stack_buf + sec_key.size(), ws_guid.data(), ws_guid.size());
        auto encoded = detail::base64_encode(
            detail::sha1(std::string_view{stack_buf, sec_key.size() + ws_guid.size()}));
        if (encoded.size() == 28U)
        {
            std::memcpy(cached_key.data(), sec_key.data(), sec_key.size());
            cached_key_len = sec_key.size();
            std::memcpy(cached_accept.data(), encoded.data(), 28U);
            out_accept = cached_accept;
            return std::string_view{out_accept.data(), out_accept.size()};
        }
    }
    auto computed = compute_accept_key(sec_key);
    if (computed.size() != 28U)
        return std::unexpected(make_error_code(ws_errc::handshake_failed));
    std::memcpy(out_accept.data(), computed.data(), 28U);
    return std::string_view{out_accept.data(), out_accept.size()};
}
} // namespace detail

auto build_upgrade_response(std::string_view accept_key,
    std::string_view subprotocol) -> http::response
{
    http::response response(http::status::switching_protocols);
    response.set_header("Upgrade", "websocket");
    response.set_header("Connection", "Upgrade");
    response.set_header("Sec-WebSocket-Accept", accept_key);
    if (!subprotocol.empty())
        response.set_header("Sec-WebSocket-Protocol", subprotocol);
    return response;
}
} // namespace cnetmod::ws
