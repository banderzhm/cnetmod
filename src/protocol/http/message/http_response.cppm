module;

#include <cnetmod/config.hpp>

export module cnetmod.protocol.http:response;
// Protocol-qualified filename prevents duplicate source basenames.

import std;
import cnetmod.protocol.http.semantics;
import :cookie;

namespace cnetmod::http {

/**
 * @brief Immutable response shape prepared once for repeated delivery.
 *
 * The normal response state is still populated for middleware and non-H1
 * transports. HTTP/1.1 may reuse the encoded bytes when the server has no
 * dynamic response headers and no later middleware changes the response.
 */
export class prepared_response
{
public:
    prepared_response(int status_code, std::string content_type,
        std::string body);

    [[nodiscard]] auto status_code() const noexcept -> int;
    [[nodiscard]] auto content_type() const noexcept -> std::string_view;
    [[nodiscard]] auto body() const noexcept
        -> const std::shared_ptr<const std::string>&;

private:
    friend class response;

    int status_code_{};
    std::string content_type_;
    std::string content_length_;
    std::shared_ptr<const std::string> body_;
    std::shared_ptr<const std::string> encoded_h1_;
};

// =============================================================================
// response — HTTP Response Builder
// =============================================================================

export class response
{
public:
    response();

    explicit response(int status_code,
        http_version version = http_version::http_1_1);

    // --- Settings ---

    auto set_status(int code) noexcept -> response&;
    auto set_status_message(std::string_view msg) -> response&;
    auto set_version(http_version v) noexcept -> response&;

    auto set_header(std::string_view key, std::string_view value) -> response&;

    /// Set a header from an already-owned value. This avoids a second
    /// allocation when a server-side cache has just produced the value.
    auto set_header_owned(std::string_view key, std::string value) -> response&;

    /// Set Content-Type through its fixed response slot. This is the common
    /// text/JSON/HTML response path and avoids generic header-name dispatch.
    auto set_content_type(std::string_view value) -> response&;

    auto append_header(std::string_view key, std::string_view value)
        -> response&;

    auto set_trailer(std::string_view key, std::string_view value) -> response&;

    auto append_trailer(std::string_view key, std::string_view value)
        -> response&;

    auto remove_header(std::string_view key) -> response&;

    /// Omit the optional HTTP/2 Content-Length header on END_STREAM responses
    /// (RFC 9113 §8.1.1). Ignored on HTTP/1.1 where Content-Length is required.
    auto set_omit_h2_content_length(bool omit) noexcept -> response&
    {
        omit_h2_content_length_ = omit;
        return *this;
    }

    [[nodiscard]] auto omit_h2_content_length() const noexcept -> bool
    {
        return omit_h2_content_length_;
    }

    /// Schedule a non-blocking server-side delay before transmitting this
    /// response (useful for rate-limiting, tarpitting, or simulated latency
    /// without allocating a per-request child coroutine frame).
    auto set_response_delay(std::chrono::nanoseconds delay) noexcept -> response&
    {
        response_delay_ns_ = delay.count() > 0
            ? static_cast<std::uint64_t>(delay.count())
            : 0U;
        return *this;
    }

    [[nodiscard]] auto response_delay_ns() const noexcept -> std::uint64_t
    {
        return response_delay_ns_;
    }

    auto set_body(std::string_view body) -> response&;

    auto set_body(std::string body) -> response&;

    /// Generate a body directly in the response-owned reusable buffer.
    /// The generator must return expected<void, error_code>. On failure the
    /// partial body is discarded and Content-Length is reset to zero.
    template <typename Generator>
    requires std::same_as<std::invoke_result_t<Generator&, std::string&>,
        std::expected<void, std::error_code>>
    auto generate_body(Generator&& generator)
        -> std::expected<void, std::error_code>
    {
        invalidate_prepared_h1();
        restore_generation_buffer();
        shared_body_.reset();
        borrowed_body_ = {};
        borrowed_lease_.reset();
        borrowed_preencoded_h2_headers_ = nullptr;
        borrowed_h1_headers_ = {};
        body_source_.reset();
        direct_body_writer_ = nullptr;
        direct_body_max_bytes_ = 0U;
        body_.clear();
        auto generated = std::invoke(generator, body_);
        if (!generated)
            body_.clear();
        refresh_content_length();
        return generated;
    }

    /// Transform the current body through response-owned scratch storage.
    /// The transformer returns true to commit the generated output, false to
    /// retain the original body, or an error. Both buffers keep their capacity
    /// across reset(), which avoids alternating allocation of source and
    /// encoded bodies on a persistent connection.
    template <typename Transformer>
    requires std::same_as<std::invoke_result_t<Transformer&,
                              std::string_view, std::string&>,
        std::expected<bool, std::error_code>>
    auto transform_body(Transformer&& transformer)
        -> std::expected<bool, std::error_code>
    {
        invalidate_prepared_h1();
        const auto input = body();
        transformed_body_.clear();
        auto transformed = std::invoke(
            transformer, input, transformed_body_);
        if (!transformed || !*transformed)
        {
            transformed_body_.clear();
            return transformed;
        }
        shared_body_.reset();
        borrowed_body_ = {};
        borrowed_lease_.reset();
        borrowed_preencoded_h2_headers_ = nullptr;
        borrowed_h1_headers_ = {};
        body_source_.reset();
        body_.swap(transformed_body_);
        body_is_transformed_ = true;
        refresh_content_length();
        return true;
    }

    /// Reuse immutable buffered content without copying it into every
    /// response. The storage remains alive until the transport consumes it.
    auto set_shared_body(std::shared_ptr<const std::string> body) -> response&;

    /// Reuse immutable buffered content without changing Content-Length.
    /// This is for responses whose complete header block was prepared with
    /// the same body and is installed separately.
    auto set_shared_body_preserve_headers(
        std::shared_ptr<const std::string> body) -> response&;

    /// Borrow immutable content pinned by a worker-local RCU lease with zero
    /// per-request copies and zero cross-core atomic refcount updates.
    auto set_borrowed_body(std::string_view body, borrowed_lease lease)
        -> response&;

    /// Borrow immutable content without mutating header slots (paired with
    /// pre-formatted H1 or pre-encoded H2 headers).
    auto set_borrowed_body_preserve_headers(
        std::string_view body, borrowed_lease lease) -> response&;

    /// Attach a non-owning pre-encoded HTTP/1.1 header block (status line and
    /// headers without the final CRLF) kept alive by the response's lease.
    auto set_borrowed_h1_headers(std::string_view headers) noexcept
        -> response&;

    /// Attach a non-owning pre-encoded HTTP/2 HPACK header block kept alive by
    /// the response's lease.
    auto set_borrowed_preencoded_h2_headers(
        const preencoded_header_block* block) noexcept -> response&;

    auto set_body_preserve_headers(std::string body) -> response&;

    /// Apply an immutable response while retaining the regular observable
    /// status, headers and body for middleware and HTTP/2/3 transports.
    auto set_prepared(const prepared_response& value) -> response&;

    /// Install a pull-based response body. The transport consumes the source
    /// with back-pressure after the handler returns; this keeps file and
    /// generated streaming responses protocol-neutral across HTTP/1, HTTP/2,
    /// and TLS.
    auto set_body_source(std::shared_ptr<response_body_source> source)
        -> response&;

    /// Reset this builder while retaining allocated storage for connection-local
    /// response reuse.
    void reset(int status_code = 200,
        http_version version = http_version::http_1_1) noexcept;

    /// Set cookie (simplified interface)
    auto set_cookie(std::string_view name, std::string_view value,
        std::string_view domain = {}, std::string_view path = "/",
        std::optional<std::chrono::seconds> max_age = std::nullopt,
        bool secure = false, bool http_only = false) -> response&;

    /// Set cookie (full control)
    auto set_cookie(const cookie& c) -> response&;

    // --- Access ---

    [[nodiscard]] auto status_code() const noexcept -> int;
    [[nodiscard]] auto version() const noexcept -> http_version;
    [[nodiscard]] auto headers() const -> const header_map&;
    /// Return all independent values for `key` (ASCII case-insensitive) in wire
    /// order. Preserves multiple Set-Cookie headers without comma-merging.
    [[nodiscard]] auto get_headers(std::string_view key) const
        -> std::vector<std::string_view>;
    /// Return all response header fields in wire order, expanding repeated
    /// headers (such as multiple Set-Cookie fields) as independent entries.
    [[nodiscard]] auto header_fields() const
        -> std::vector<std::pair<std::string, std::string>>;
    [[nodiscard]] auto trailers() const noexcept -> const header_map&;
    [[nodiscard]] auto body() const noexcept -> std::string_view;

    [[nodiscard]] auto take_headers() -> header_map;

    /// Move every response header directly into a transport-owned
    /// representation without first materializing the compatibility
    /// `header_map` snapshot. Transports should prefer this overload on their
    /// hot path; `headers()` and the no-argument `take_headers()` remain the
    /// associative-container API for applications.
    template <typename Visitor>
    void take_headers(Visitor&& visitor)
    {
        invalidate_prepared_h1();
        if (has_cached_date_header_)
            std::invoke(visitor, std::string{"Date"},
                std::string{cached_date_header_.data(),
                    cached_date_header_.size()});
        auto active = active_common_headers_;
        while (active != 0)
        {
            const auto slot = static_cast<std::size_t>(std::countr_zero(active));
            std::invoke(visitor,
                std::string{common_header_name(slot)},
                std::move(common_headers_[slot]));
            common_headers_[slot].clear();
            active &= static_cast<std::uint16_t>(active - 1U);
        }
        for (auto& [name, value] : headers_)
            std::invoke(visitor, std::move(name), std::move(value));

        headers_.clear();
        active_common_headers_ = 0;
        headers_snapshot_.clear();
        headers_snapshot_valid_ = false;
        has_cached_date_header_ = false;
    }

    [[nodiscard]] auto header_count() const noexcept -> std::size_t;
    /// Fast path for HTTP/2: returns the Content-Type value view when this
    /// response carries only Content-Type (and optional auto Content-Length)
    /// with no Date cache, extra headers, or trailers.
    [[nodiscard]] auto simple_content_type_only() const noexcept -> std::string_view
    {
        if (!has_cached_date_header_ && headers_.empty() && trailers_.empty() &&
            (active_common_headers_ == 0x2U || active_common_headers_ == 0x3U))
            return common_headers_[1];
        return {};
    }
    [[nodiscard]] auto take_trailers() noexcept -> header_map;
    [[nodiscard]] auto take_body() noexcept -> std::string;
    [[nodiscard]] auto shared_body() const noexcept
        -> const std::shared_ptr<const std::string>&;
    [[nodiscard]] auto take_shared_body() noexcept
        -> std::shared_ptr<const std::string>;
    [[nodiscard]] auto body_source() const noexcept
        -> const std::shared_ptr<response_body_source>&;
    [[nodiscard]] auto take_body_source() noexcept
        -> std::shared_ptr<response_body_source>;

    /// Attach a fully encoded HTTP/2 header block for a fixed response shape.
    /// Transports may send it verbatim instead of rebuilding and re-encoding
    /// the status line and fields for every request.
    auto set_preencoded_h2_headers(
        std::shared_ptr<const preencoded_header_block> block) -> response&;
    [[nodiscard]] auto preencoded_h2_headers() const noexcept
        -> const std::shared_ptr<const preencoded_header_block>&;
    [[nodiscard]] auto take_preencoded_h2_headers() noexcept
        -> std::shared_ptr<const preencoded_header_block>;

    [[nodiscard]] auto borrowed_body() const noexcept -> std::string_view;
    [[nodiscard]] auto has_borrowed_lease() const noexcept -> bool;
    [[nodiscard]] auto take_borrowed_lease() noexcept -> borrowed_lease;
    [[nodiscard]] auto borrowed_preencoded_h2_headers() const noexcept
        -> const preencoded_header_block*;
    [[nodiscard]] auto take_borrowed_preencoded_h2_headers() noexcept
        -> const preencoded_header_block*;

    [[nodiscard]] auto get_header(std::string_view key) const -> std::string_view;

    // --- Serialization ---

    enum class header_order
    {
        storage, // Cached slots first: retain the ordinary response fast path.
        name     // Case-insensitive name order for stable wire contracts.
    };

    /// Serialize to complete HTTP response string.
    [[nodiscard]] auto serialize(header_order order = header_order::storage) const -> std::string;

    /// Serialize into caller-owned storage. Reusing the storage avoids a
    /// transient allocation for every response on a keep-alive connection.
    void serialize_to(std::string& output) const;

    /// Append a complete response to existing caller-owned storage. This is
    /// used by HTTP/1 pipelining to submit several ordered responses with one
    /// kernel write while keeping serialize_to()'s replacement semantics.
    void append_serialized_to(std::string& output) const;
    /// Append the status line and header block only, leaving body() for the
    /// caller to transmit from its own storage (gather writes of large or
    /// shared bodies). `reserve_extra` sizes the reservation for bytes the
    /// caller will append afterwards.
    void append_serialized_headers_to(std::string& output,
        std::size_t reserve_extra = 0,
        header_order order = header_order::storage) const;

    /// Install a fixed-width, server-generated IMF-fixdate without allocating
    /// a header-map value. A later explicit `set_header("Date", ...)` retains
    /// the normal response-builder override semantics.
    void set_cached_date_header(std::array<char, 29U> value) noexcept;

    using direct_body_writer_fn =
        std::size_t (*)(char* dst, std::size_t max_bytes, const void* ctx) noexcept;

    /// Stream-write the response body directly into the transport's outbound
    /// frame buffer on HTTP/2 (zero intermediate body copy), or into the
    /// response body buffer on HTTP/1.1.
    template <typename Ctx>
    requires (std::is_trivially_copyable_v<Ctx> && sizeof(Ctx) <= 24U && alignof(Ctx) <= 8U)
    void set_direct_body_writer(direct_body_writer_fn fn, std::size_t max_bytes,
        const Ctx& ctx) noexcept
    {
        if (version_ == http_version::http_2)
        {
            invalidate_prepared_h1();
            shared_body_.reset();
            borrowed_body_ = {};
            borrowed_lease_.reset();
            borrowed_preencoded_h2_headers_ = nullptr;
            borrowed_h1_headers_ = {};
            body_source_.reset();
            body_.clear();
            direct_body_writer_ = fn;
            direct_body_max_bytes_ = max_bytes;
            std::memcpy(direct_body_ctx_.data(), &ctx, sizeof(Ctx));
            has_extended_state_ = true;
            return;
        }
        (void)generate_body([&](std::string& out) -> std::expected<void, std::error_code>
        {
            out.resize_and_overwrite(max_bytes, [&](char* buf, std::size_t cap) noexcept
            {
                return fn(buf, cap, &ctx);
            });
            return {};
        });
    }

    [[nodiscard]] auto direct_body_writer() const noexcept -> direct_body_writer_fn
    {
        return direct_body_writer_;
    }
    [[nodiscard]] auto direct_body_max_bytes() const noexcept -> std::size_t
    {
        return direct_body_max_bytes_;
    }
    [[nodiscard]] auto direct_body_ctx() const noexcept -> const std::array<std::byte, 24U>&
    {
        return direct_body_ctx_;
    }

    [[nodiscard]] auto cached_date_header() const noexcept -> std::string_view;

private:
    friend class server;

    [[nodiscard]] auto has_content_length() const noexcept -> bool;
    [[nodiscard]] auto is_streamed() const noexcept -> bool;

    static constexpr std::size_t common_header_count = 12;

    [[nodiscard]] auto common_header_present(std::size_t slot) const noexcept -> bool
    {
        return (active_common_headers_ & static_cast<std::uint16_t>(1U << slot)) != 0U;
    }

    [[nodiscard]] static auto common_header_slot(std::string_view key) noexcept
        -> std::optional<std::size_t>;
    [[nodiscard]] static auto common_header_name(std::size_t slot) noexcept
        -> std::string_view;
    void invalidate_headers_snapshot() noexcept;
    void materialize_headers() const;
    auto set_common_header(std::size_t slot, std::string_view value)
        -> response&;
    auto set_common_header_owned(std::size_t slot, std::string value)
        -> response&;
    void refresh_content_length();
    void restore_generation_buffer() noexcept;
    void invalidate_prepared_h1() noexcept;
    void reset_extended() noexcept;

    int status_code_ = 200;
    std::string status_msg_;
    http_version version_ = http_version::http_1_1;
    header_map headers_;
    std::vector<std::pair<std::string, std::string>> repeated_headers_;
    std::array<std::string, common_header_count> common_headers_{};
    std::uint16_t active_common_headers_{};
    bool has_extended_state_{false};
    bool omit_h2_content_length_{false};
    std::uint64_t response_delay_ns_{0U};
    mutable header_map headers_snapshot_;
    mutable bool headers_snapshot_valid_{};
    header_map trailers_;
    std::string body_;
    std::string transformed_body_;
    bool body_is_transformed_{};
    std::shared_ptr<const std::string> shared_body_;
    std::string_view borrowed_body_;
    borrowed_lease borrowed_lease_;
    std::string_view borrowed_h1_headers_;
    const preencoded_header_block* borrowed_preencoded_h2_headers_{};
    std::shared_ptr<response_body_source> body_source_;
    std::shared_ptr<const preencoded_header_block> preencoded_h2_headers_;
    std::shared_ptr<const std::string> prepared_h1_;
    bool prepared_h1_valid_{};
    std::array<char, 29U> cached_date_header_{};
    bool has_cached_date_header_ = false;
    direct_body_writer_fn direct_body_writer_{};
    std::size_t direct_body_max_bytes_{};
    alignas(8) std::array<std::byte, 24U> direct_body_ctx_{};
};

} // namespace cnetmod::http
