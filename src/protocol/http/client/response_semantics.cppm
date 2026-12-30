module;

#include <cnetmod/config.hpp>

export module cnetmod.protocol.http:client_response_semantics;

import std;
import cnetmod.protocol.http.semantics;
import :response;
import :cookie;

namespace cnetmod::http::detail {

// =============================================================================
// Shared HTTP Client Response Semantics (RFC 9110 / 9112 / 9113 / 9114)
//
// Unified response state machine shared across HTTP/1.1, HTTP/2, and HTTP/3:
//   - 1xx informational responses (e.g. 100/102/103 Early Hints) isolated
//   - HEAD / 204 / 304 no-body semantics enforced
//   - Repeated response headers preserved via append_header()
//   - Case-insensitive Set-Cookie extraction into cookie_jar
//   - Trailing headers isolated strictly in append_trailer()
//   - O(N) body accumulation and header-preserving finalization
// =============================================================================

export enum class client_response_phase : std::uint8_t
{
    informational,
    headers_received,
    trailers_received,
    completed,
    reset,
};

export [[nodiscard]] inline auto iequals_ascii(
    std::string_view a, std::string_view b) noexcept -> bool
{
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i)
    {
        const auto ca = static_cast<unsigned char>(a[i]);
        const auto cb = static_cast<unsigned char>(b[i]);
        const auto la = (ca >= 'A' && ca <= 'Z') ? static_cast<unsigned char>(ca + ('a' - 'A')) : ca;
        const auto lb = (cb >= 'A' && cb <= 'Z') ? static_cast<unsigned char>(cb + ('a' - 'A')) : cb;
        if (la != lb)
            return false;
    }
    return true;
}

export [[nodiscard]] inline constexpr auto response_forbids_content(
    int status_code, bool is_head_request) noexcept -> bool
{
    return is_head_request ||
        (status_code >= 100 && status_code < 200) ||
        status_code == 204 ||
        status_code == 304;
}

export inline void apply_response_cookies(const response& resp, cookie_jar* cookies)
{
    if (cookies == nullptr)
        return;
    for (const auto value : resp.get_headers("Set-Cookie"))
        cookies->add_from_header(value);
}

export class client_response_assembler
{
public:
    explicit client_response_assembler(
        http_version version = http_version::http_2,
        bool is_head_request = false)
        : resp_(200, version), is_head_request_(is_head_request)
    {
    }

    void reset_for(http_version version, bool is_head_request,
        std::size_t max_body_bytes = 0U)
    {
        resp_ = response(200, version);
        body_acc_.clear();
        consumed_bytes_ = 0;
        is_head_request_ = is_head_request;
        max_body_bytes_ = max_body_bytes;
        phase_ = client_response_phase::informational;
        error_ = {};
    }

    void set_body_limit(std::size_t max_body_bytes) noexcept
    {
        max_body_bytes_ = max_body_bytes;
    }

    [[nodiscard]] auto phase() const noexcept -> client_response_phase { return phase_; }
    [[nodiscard]] auto is_terminal() const noexcept -> bool
    {
        return phase_ == client_response_phase::completed ||
               phase_ == client_response_phase::reset;
    }
    [[nodiscard]] auto forbids_body() const noexcept -> bool
    {
        return response_forbids_content(resp_.status_code(), is_head_request_);
    }
    [[nodiscard]] auto error() const noexcept -> std::error_code { return error_; }

    void mark_reset(std::error_code ec) noexcept
    {
        phase_ = client_response_phase::reset;
        error_ = ec;
    }

    /// Consumes a complete decoded header or trailer block.
    /// `fields` is any range of objects exposing `.name` and `.value` (or
    /// structured-bindable `[name, value]` pairs).
    /// Returns true if the stream reached the completed state via end_stream.
    template <typename FieldRange>
    [[nodiscard]] auto on_header_block(const FieldRange& fields, bool end_stream,
        cookie_jar* cookies = nullptr)
        -> std::expected<bool, std::error_code>
    {
        if (phase_ == client_response_phase::informational)
        {
            int status = 0;
            bool has_status = false;
            for (const auto& field : fields)
            {
                const std::string_view name = field.name;
                const std::string_view value = field.value;
                if (name == ":status")
                {
                    if (has_status)
                        return std::unexpected(make_error_code(std::errc::protocol_error));
                    const auto [end, ec] = std::from_chars(
                        value.data(), value.data() + value.size(), status);
                    if (ec != std::errc{} || end != value.data() + value.size() ||
                        status < 100 || status > 999)
                        return std::unexpected(make_error_code(std::errc::protocol_error));
                    has_status = true;
                }
                else if (name.starts_with(':'))
                {
                    return std::unexpected(make_error_code(std::errc::protocol_error));
                }
            }
            if (!has_status)
                return std::unexpected(make_error_code(std::errc::protocol_error));

            // 1xx informational responses (e.g. 100 Continue, 103 Early Hints)
            // must not pollute final response headers or end the stream.
            if (status >= 100 && status < 200 && status != 101)
            {
                if (end_stream)
                    return std::unexpected(make_error_code(std::errc::protocol_error));
                return false;
            }

            resp_.set_status(status);
            for (const auto& field : fields)
            {
                const std::string_view name = field.name;
                if (!name.starts_with(':'))
                    resp_.append_header(name, field.value);
            }
            phase_ = client_response_phase::headers_received;
        }
        else if (phase_ == client_response_phase::headers_received)
        {
            // Trailing header block (RFC 9110 §6.5 / RFC 9113 §8.1).
            for (const auto& field : fields)
            {
                const std::string_view name = field.name;
                if (name.starts_with(':'))
                    return std::unexpected(make_error_code(std::errc::protocol_error));
                resp_.append_trailer(name, field.value);
            }
            phase_ = client_response_phase::trailers_received;
        }
        else
        {
            return std::unexpected(make_error_code(std::errc::protocol_error));
        }

        if (end_stream)
        {
            finalize(cookies);
            return true;
        }
        return false;
    }

    /// Consumes a pre-decoded final response status + headers (used by H3).
    /// Accepts either map-like `[name, value]` entries or `header_field` structs.
    template <typename HeaderRange>
    [[nodiscard]] auto on_final_headers(int status, const HeaderRange& headers)
        -> std::expected<void, std::error_code>
    {
        if (phase_ != client_response_phase::informational)
            return std::unexpected(make_error_code(std::errc::protocol_error));
        if (status < 100 || status > 999)
            return std::unexpected(make_error_code(std::errc::protocol_error));
        resp_.set_status(status);
        for (const auto& entry : headers)
        {
            if constexpr (requires { entry.name; entry.value; })
            {
                if (!std::string_view{entry.name}.starts_with(':'))
                    resp_.append_header(entry.name, entry.value);
            }
            else
            {
                const auto& [name, value] = entry;
                if (!std::string_view{name}.starts_with(':'))
                    resp_.append_header(name, value);
            }
        }
        phase_ = client_response_phase::headers_received;
        return {};
    }

    /// Consumes a pre-decoded trailer map (used by H3).
    template <typename TrailerRange>
    [[nodiscard]] auto on_trailers(const TrailerRange& trailers)
        -> std::expected<void, std::error_code>
    {
        if (phase_ != client_response_phase::headers_received)
            return std::unexpected(make_error_code(std::errc::protocol_error));
        for (const auto& [name, value] : trailers)
        {
            if (std::string_view{name}.starts_with(':'))
                return std::unexpected(make_error_code(std::errc::protocol_error));
            resp_.append_trailer(name, value);
        }
        phase_ = client_response_phase::trailers_received;
        return {};
    }

    /// Appends decoded body bytes and enforces HEAD / 204 / 304 no-body rules.
    [[nodiscard]] auto on_body_chunk(std::string_view chunk, bool end_stream,
        cookie_jar* cookies = nullptr)
        -> std::expected<bool, std::error_code>
    {
        if (phase_ != client_response_phase::headers_received)
            return std::unexpected(make_error_code(std::errc::protocol_error));
        if (!chunk.empty())
        {
            if (forbids_body())
                return std::unexpected(make_error_code(std::errc::protocol_error));
            if (max_body_bytes_ != 0U &&
                (chunk.size() > max_body_bytes_ || consumed_bytes_ + body_acc_.size() > max_body_bytes_ - chunk.size()))
                return std::unexpected(make_error_code(std::errc::message_size));
            body_acc_.append(chunk);
        }
        if (end_stream)
        {
            finalize(cookies);
            return true;
        }
        return false;
    }

    void finalize(cookie_jar* cookies = nullptr)
    {
        if (!forbids_body() && !body_acc_.empty())
            resp_.set_body_preserve_headers(std::move(body_acc_));
        else
            body_acc_.clear();
        apply_response_cookies(resp_, cookies);
        phase_ = client_response_phase::completed;
    }

    /// Transfer only DATA already consumed by an interactive producer.
    /// Finalized bytes remain in the returned response.
    [[nodiscard]] auto take_pending_data() -> std::string
    {
        consumed_bytes_ += body_acc_.size();
        return std::exchange(body_acc_, {});
    }

    [[nodiscard]] auto take_response() -> response
    {
        return std::move(resp_);
    }

private:
    response resp_;
    std::string body_acc_;
    std::size_t consumed_bytes_{};
    bool is_head_request_ = false;
    std::size_t max_body_bytes_ = 0U;
    client_response_phase phase_ = client_response_phase::informational;
    std::error_code error_{};
};

} // namespace cnetmod::http::detail
