struct quic_aead_context
{
    inline quic_aead_context()
    {
        EVP_AEAD_CTX_zero(&context);
    }

    inline ~quic_aead_context()
    {
        EVP_AEAD_CTX_cleanup(&context);
    }

    quic_aead_context(const quic_aead_context&) = delete;
    auto operator=(const quic_aead_context&) -> quic_aead_context& = delete;

    EVP_AEAD_CTX context;
    // Header-protection AES-ECB schedule. It is derived from the immutable
    // hp_key of the same key generation, so it is computed once per key
    // instead of once per sent or received packet.
    mutable AES_KEY hp_aes_key{};
    mutable bool hp_aes_ready{false};
};

namespace detail {

    /// QUIC variable-length integer encoding (RFC 9000 §16)
    [[nodiscard]] inline auto encode_varint_vec(std::uint64_t value)
        -> std::vector<std::byte>
    {
        std::vector<std::byte> out;
        if (value <= 0x3f)
        {
            out.push_back(static_cast<std::byte>(value));
        }
        else if (value <= 0x3fff)
        {
            out.push_back(static_cast<std::byte>(0x40 | (value >> 8)));
            out.push_back(static_cast<std::byte>(value & 0xff));
        }
        else if (value <= 0x3fffffff)
        {
            out.push_back(static_cast<std::byte>(0x80 | (value >> 24)));
            out.push_back(static_cast<std::byte>((value >> 16) & 0xff));
            out.push_back(static_cast<std::byte>((value >> 8) & 0xff));
            out.push_back(static_cast<std::byte>(value & 0xff));
        }
        else
        {
            for (int shift = 56; shift >= 0; shift -= 8)
            {
                out.push_back(static_cast<std::byte>((value >> shift) & 0xff));
            }
            out[0] |= static_cast<std::byte>(0xc0);
        }
        return out;
    }

    /// Decode a QUIC varint; returns (value, consumed) or an error
    [[nodiscard]] inline auto decode_varint_view(std::span<const std::byte> data)
        -> std::expected<std::pair<std::uint64_t, std::size_t>, std::error_code>
    {
        if (data.empty())
        {
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        }

        const auto prefix = std::to_integer<int>(data[0]) >> 6;
        const std::size_t len = std::size_t{1} << prefix;
        if (data.size() < len)
        {
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        }

        std::uint64_t value = std::to_integer<std::uint64_t>(data[0]) & 0x3f;
        for (std::size_t i = 1; i < len; ++i)
        {
            value = (value << 8) | std::to_integer<std::uint64_t>(data[i]);
        }
        return std::pair{value, len};
    }

    /// Encode a 64-bit integer in network byte order
    [[nodiscard]] inline auto encode_uint64_be(std::uint64_t value)
        -> std::array<std::byte, 8>
    {
        std::array<std::byte, 8> out{};
        for (int i = 0; i < 8; ++i)
        {
            out[i] = static_cast<std::byte>((value >> (56 - 8 * i)) & 0xff);
        }
        return out;
    }

    /// Parse a 64-bit big-endian integer
    [[nodiscard]] inline auto read_uint64_be(const std::byte* data) noexcept
        -> std::uint64_t
    {
        std::uint64_t value = 0;
        for (int i = 0; i < 8; ++i)
        {
            value = (value << 8) | std::to_integer<std::uint64_t>(data[i]);
        }
        return value;
    }

    /// AEAD/digest parameters of a TLS 1.3 cipher suite (RFC 9001 §5)
    struct cipher_traits
    {
        const EVP_AEAD* aead;
        const EVP_MD* digest;
        std::size_t key_len;
        std::size_t tag_len;
    };

    [[nodiscard]] inline auto lookup_cipher_traits(std::uint32_t cipher_id)
        -> std::optional<cipher_traits>
    {
        switch (cipher_id)
        {
        case SSL_CIPHER_AES_128_GCM_SHA256:
            return cipher_traits{
                EVP_aead_aes_128_gcm(), EVP_sha256(), 16, 16};
        case SSL_CIPHER_AES_256_GCM_SHA384:
            return cipher_traits{
                EVP_aead_aes_256_gcm(), EVP_sha384(), 32, 16};
        case SSL_CIPHER_CHACHA20_POLY1305_SHA256:
            return cipher_traits{
                EVP_aead_chacha20_poly1305(), EVP_sha256(), 32, 16};
        default:
            return std::nullopt;
        }
    }

} // namespace detail

