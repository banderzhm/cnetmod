module;

// This translation unit only uses BoringSSL's QUIC/TLS primitives.  Do not
// include platform socket headers here: Windows SDK certificate macros (for
// example X509_NAME) collide with BoringSSL's generated stack declarations.

#include <cnetmod/config.hpp>

#ifdef CNETMOD_HAS_SSL
    #ifdef CNETMOD_ENABLE_QUIC

        #include <openssl/aead.h>
        #include <openssl/aes.h>
        #include <openssl/chacha.h>
        #include <openssl/err.h>
        #include <openssl/evp.h>
        #include <openssl/hkdf.h>
        #include <openssl/ssl.h>

    #endif // CNETMOD_ENABLE_QUIC
#endif     // CNETMOD_HAS_SSL

module cnetmod.protocol.quic;

import std;

#ifdef CNETMOD_HAS_SSL
    #ifdef CNETMOD_ENABLE_QUIC

import cnetmod.core.ssl;
import cnetmod.core.buffer;
import :crypto;

namespace cnetmod::quic {

#include "quic_crypto_shared.inc"

// =============================================================================
// Header protection (RFC 9001 §5.4)
// =============================================================================

namespace {

    auto aead_context_for(const quic_level_keys& keys)
        -> std::expected<const quic_aead_context*, std::error_code>;

    /// Returns the cached AES-ECB schedule used for header protection.
    /// The schedule is immutable for a key generation, so rebuilding it for
    /// every packet only repeated AES key expansion work.
    auto hp_aes_schedule(const quic_level_keys& keys)
        -> std::expected<const AES_KEY*, std::error_code>
    {
        auto context = aead_context_for(keys);
        if (!context)
            return std::unexpected(context.error());
        if (!(*context)->hp_aes_ready)
        {
            const auto key_bits = keys.hp_key.size() * CHAR_BIT;
            if (AES_set_encrypt_key(keys.hp_key.data(),
                    static_cast<int>(key_bits), &(*context)->hp_aes_key) != 0)
            {
                return std::unexpected(make_ssl_error());
            }
            (*context)->hp_aes_ready = true;
        }
        return std::addressof((*context)->hp_aes_key);
    }

} // namespace

namespace detail {

    /// Compute the 5-byte header protection mask from the sample
    /// (AES-ECB for AES suites, ChaCha20 for ChaCha20-Poly1305).
    [[nodiscard]] inline auto compute_hp_mask(
        const quic_level_keys& keys,
        std::span<const std::byte> sample)
        -> std::expected<std::array<std::uint8_t, 5>, std::error_code>
    {
        std::array<std::uint8_t, 5> mask{};

        if (sample.size() < 16 || keys.hp_key.empty())
        {
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        }

        const auto* sample_u8 = reinterpret_cast<const std::uint8_t*>(sample.data());

        if (keys.cipher_id == SSL_CIPHER_CHACHA20_POLY1305_SHA256)
        {
            // counter = sample[0..3], nonce = sample[4..15]
            const auto counter = static_cast<std::uint32_t>(sample_u8[0]) |
                (static_cast<std::uint32_t>(sample_u8[1]) << 8U) |
                (static_cast<std::uint32_t>(sample_u8[2]) << 16U) |
                (static_cast<std::uint32_t>(sample_u8[3]) << 24U);

            std::array<std::uint8_t, 5> zeros{};
            std::array<std::uint8_t, 12> nonce{};
            std::copy_n(sample_u8 + 4, 12, nonce.begin());

            CRYPTO_chacha_20(
                mask.data(), zeros.data(), zeros.size(),
                keys.hp_key.data(), nonce.data(), counter);
        }
        else
        {
            // AES header protection uses AES-ECB over the 16-byte sample
            const auto key_bits = keys.hp_key.size() * CHAR_BIT;
            if (key_bits != 128 && key_bits != 256)
            {
                return std::unexpected(
                    std::make_error_code(std::errc::not_supported));
            }

            AES_KEY fallback_key;
            const AES_KEY* aes_key = nullptr;
            if (keys.aead != nullptr && !keys.aead_key.empty())
            {
                auto schedule = hp_aes_schedule(keys);
                if (!schedule)
                    return std::unexpected(schedule.error());
                aes_key = *schedule;
            }
            else
            {
                // Partial fixtures may carry header-protection material only.
                if (AES_set_encrypt_key(keys.hp_key.data(),
                        static_cast<int>(key_bits), &fallback_key) != 0)
                {
                    return std::unexpected(make_ssl_error());
                }
                aes_key = &fallback_key;
            }

            std::array<std::uint8_t, 16> block{};
            AES_encrypt(sample_u8, block.data(), aes_key);
            std::copy_n(block.begin(), 5, mask.begin());
        }

        return mask;
    }

} // namespace detail

auto protect_header(const quic_level_keys& keys, std::span<std::byte> packet,
    std::size_t packet_number_offset, bool long_header)
    -> std::expected<void, std::error_code>
{
    // The sample starts four bytes after the packet-number field, even when
    // the encoded packet number itself is shorter (RFC 9001 §5.4.2).
    constexpr std::size_t sample_offset = 4;
    if (packet_number_offset >= packet.size() ||
        packet_number_offset + sample_offset + 16 > packet.size())
    {
        return std::unexpected(std::make_error_code(std::errc::message_size));
    }
    const auto pn_length = (std::to_integer<std::uint8_t>(packet.front()) & 0x03U) + 1U;
    if (packet_number_offset + pn_length > packet.size())
        return std::unexpected(std::make_error_code(std::errc::bad_message));
    auto mask = detail::compute_hp_mask(keys,
        std::span<const std::byte>{packet}.subspan(packet_number_offset + sample_offset, 16));
    if (!mask)
        return std::unexpected(mask.error());
    packet.front() ^= static_cast<std::byte>(mask->at(0) & (long_header ? 0x0f : 0x1f));
    for (std::size_t i = 0; i < pn_length; ++i)
        packet[packet_number_offset + i] ^= static_cast<std::byte>(mask->at(i + 1));
    return {};
}

auto unprotect_header(const quic_level_keys& keys, std::span<std::byte> packet,
    std::size_t packet_number_offset, bool long_header)
    -> std::expected<std::size_t, std::error_code>
{
    constexpr std::size_t sample_offset = 4;
    if (packet_number_offset >= packet.size() ||
        packet_number_offset + sample_offset + 16 > packet.size())
    {
        return std::unexpected(std::make_error_code(std::errc::message_size));
    }
    auto mask = detail::compute_hp_mask(keys,
        std::span<const std::byte>{packet}.subspan(packet_number_offset + sample_offset, 16));
    if (!mask)
        return std::unexpected(mask.error());
    packet.front() ^= static_cast<std::byte>(mask->at(0) & (long_header ? 0x0f : 0x1f));
    const auto pn_length = (std::to_integer<std::uint8_t>(packet.front()) & 0x03U) + 1U;
    if (packet_number_offset + pn_length > packet.size())
        return std::unexpected(std::make_error_code(std::errc::bad_message));
    for (std::size_t i = 0; i < pn_length; ++i)
        packet[packet_number_offset + i] ^= static_cast<std::byte>(mask->at(i + 1));
    return pn_length;
}

/// Pick the best installed key set for header protection.
/// For sending use write keys, for receiving use read keys; prefer the
/// highest encryption level with installed keys.
static auto pick_hp_keys(
    const std::array<quic_level_keys, encryption_level_count>& sets) noexcept
    -> const quic_level_keys*
{
    for (std::size_t i = encryption_level_count; i-- > 0;)
    {
        if (sets[i].valid())
        {
            return &sets[i];
        }
    }
    return nullptr;
}

auto quic_tls_session::apply_header_protection(
    std::span<const std::byte> sample,
    std::span<std::byte> protected_value)
    -> std::expected<void, std::error_code>
{
    const auto* keys = pick_hp_keys(write_keys_);
    if (keys == nullptr)
    {
        return std::unexpected(
            std::make_error_code(std::errc::operation_not_permitted));
    }

    auto mask = detail::compute_hp_mask(*keys, sample);
    if (!mask)
    {
        return std::unexpected(mask.error());
    }

    if (protected_value.empty())
    {
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }

    // First byte: protect only the low bits (long header: 4, short: 5).
    // Without header-form context we conservatively mask 5 low bits; the
    // caller passes only the packet-number region plus first byte.
    protected_value[0] ^= static_cast<std::byte>(mask->at(0) & 0x1f);
    for (std::size_t i = 1; i < protected_value.size() && i < 5; ++i)
    {
        protected_value[i] ^= static_cast<std::byte>(mask->at(i));
    }

    return {};
}

auto quic_tls_session::remove_header_protection(
    std::span<const std::byte> sample,
    std::span<const std::byte> header,
    std::span<std::byte> unprotected)
    -> std::expected<void, std::error_code>
{
    const auto* keys = pick_hp_keys(read_keys_);
    if (keys == nullptr)
    {
        return std::unexpected(
            std::make_error_code(std::errc::operation_not_permitted));
    }

    auto mask = detail::compute_hp_mask(*keys, sample);
    if (!mask)
    {
        return std::unexpected(mask.error());
    }

    if (unprotected.empty())
    {
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }

    // Determine the first-byte mask width from the long-header bit.
    // `header` carries at least the first header byte of the packet.
    const bool long_header =
        !header.empty() &&
        (std::to_integer<int>(header[0]) & 0x80) != 0;
    const std::uint8_t first_mask = long_header ? 0x0f : 0x1f;

    unprotected[0] ^= static_cast<std::byte>(mask->at(0) & first_mask);
    for (std::size_t i = 1; i < unprotected.size() && i < 5; ++i)
    {
        unprotected[i] ^= static_cast<std::byte>(mask->at(i));
    }

    return {};
}

// =============================================================================
// Packet payload AEAD (RFC 9001 §5.3)
// =============================================================================

namespace detail {

    /// Build the per-packet nonce: iv XOR packet number (RFC 9001 §5.3)
    [[nodiscard]] inline auto build_nonce(
        std::span<const std::uint8_t> iv, std::uint64_t packet_number,
        std::uint32_t path_id)
        -> std::array<std::uint8_t, 12>
    {
        std::array<std::uint8_t, 12> nonce{};
        if (iv.size() == nonce.size())
        {
            std::copy(iv.begin(), iv.end(), nonce.begin());
        }

        for (int i = 0; i < 4; ++i)
        {
            nonce[3 - i] ^= static_cast<std::uint8_t>((path_id >> (8 * i)) & 0xff);
        }
        for (int i = 0; i < 8; ++i)
        {
            nonce[11 - i] ^= static_cast<std::uint8_t>(
                (packet_number >> (8 * i)) & 0xff);
        }
        return nonce;
    }

} // namespace detail

namespace {

    auto aead_context_for(const quic_level_keys& keys)
        -> std::expected<const quic_aead_context*, std::error_code>
    {
        // The plain cached pointer is read on every packet.  A context, once
        // created, is never replaced for a key generation, and one connection
        // processes its packets on a single executor.
        if (keys.aead_context_cached != nullptr)
            return keys.aead_context_cached;

        auto cached = std::atomic_load_explicit(&keys.aead_context,
            std::memory_order_acquire);
        if (!cached)
        {
            auto created = std::make_shared<quic_aead_context>();
            if (EVP_AEAD_CTX_init(&created->context,
                    static_cast<const EVP_AEAD*>(keys.aead), keys.aead_key.data(),
                    keys.aead_key.size(), keys.tag_len, nullptr) != 1)
            {
                return std::unexpected(make_ssl_error());
            }

            std::shared_ptr<quic_aead_context> expected;
            if (!std::atomic_compare_exchange_strong_explicit(&keys.aead_context,
                    &expected, created, std::memory_order_release,
                    std::memory_order_acquire))
            {
                cached = std::move(expected);
            }
            else
                cached = std::move(created);
        }
        keys.aead_context_cached = cached.get();
        return keys.aead_context_cached;
    }

} // namespace

auto seal_payload(const quic_level_keys& keys,
    std::span<const std::byte> payload, std::span<const std::byte> header,
    std::uint64_t packet_number, std::uint32_t path_id)
    -> std::expected<std::vector<std::byte>, std::error_code>
{
    if (!keys.valid() || keys.aead == nullptr || keys.aead_key.empty() ||
        keys.aead_iv.size() != 12)
    {
        return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));
    }
    if (packet_number > ((std::uint64_t{1} << 62) - 1))
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    const auto nonce = detail::build_nonce(keys.aead_iv, packet_number, path_id);
    auto context = aead_context_for(keys);
    if (!context)
        return std::unexpected(context.error());
    std::vector<std::byte> output(payload.size() + keys.tag_len);
    std::size_t output_length{};
    const auto ok = EVP_AEAD_CTX_seal(&(*context)->context,
        reinterpret_cast<std::uint8_t*>(output.data()), &output_length, output.size(),
        nonce.data(), nonce.size(), reinterpret_cast<const std::uint8_t*>(payload.data()),
        payload.size(), reinterpret_cast<const std::uint8_t*>(header.data()), header.size());
    if (ok != 1)
        return std::unexpected(make_ssl_error());
    output.resize(output_length);
    return output;
}

auto append_sealed_payload(const quic_level_keys& keys,
    std::span<const std::byte> payload, std::vector<std::byte>& packet,
    std::uint64_t packet_number, std::uint32_t path_id)
    -> std::expected<void, std::error_code>
{
    if (!keys.valid() || keys.aead == nullptr || keys.aead_key.empty() ||
        keys.aead_iv.size() != 12)
    {
        return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));
    }
    if (packet_number > ((std::uint64_t{1} << 62) - 1))
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));

    // `packet` is reserved by all QUIC packet builders, but reconstruct the
    // associated-data span after resize so the operation remains correct if a
    // caller did not reserve enough capacity and vector storage moves.
    const auto header_size = packet.size();
    const auto output_capacity = payload.size() + keys.tag_len;
    packet.resize(header_size + output_capacity);

    const auto nonce = detail::build_nonce(keys.aead_iv, packet_number, path_id);
    auto context = aead_context_for(keys);
    if (!context)
    {
        packet.resize(header_size);
        return std::unexpected(context.error());
    }

    std::size_t output_length{};
    const auto ok = EVP_AEAD_CTX_seal(&(*context)->context,
        reinterpret_cast<std::uint8_t*>(packet.data() + header_size), &output_length,
        output_capacity, nonce.data(), nonce.size(),
        reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size(),
        reinterpret_cast<const std::uint8_t*>(packet.data()), header_size);
    if (ok != 1)
    {
        packet.resize(header_size);
        return std::unexpected(make_ssl_error());
    }
    packet.resize(header_size + output_length);
    return {};
}

auto seal_packet_payload_in_place(const quic_level_keys& keys,
    std::vector<std::byte>& packet, std::size_t header_size,
    std::uint64_t packet_number, std::uint32_t path_id)
    -> std::expected<void, std::error_code>
{
    if (!keys.valid() || keys.aead == nullptr || keys.aead_key.empty() ||
        keys.aead_iv.size() != 12)
        return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));
    if (header_size > packet.size() ||
        packet_number > ((std::uint64_t{1} << 62) - 1))
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));

    // Check before either output-size addition. Installed QUIC keys use a
    // bounded tag, but validity alone does not constrain manually built keys.
    if (keys.tag_len > packet.max_size() - packet.size())
        return std::unexpected(std::make_error_code(std::errc::message_size));
    const auto plaintext_size = packet.size() - header_size;
    // Plaintext is already live vector storage; only the tag is value-initialized.
    packet.resize(packet.size() + keys.tag_len);
    const auto nonce = detail::build_nonce(keys.aead_iv, packet_number, path_id);
    auto context = aead_context_for(keys);
    if (!context)
    {
        packet.resize(header_size);
        return std::unexpected(context.error());
    }
    // Reacquire pointers after resize. BoringSSL permits exactly equal in/out.
    auto* const plaintext = reinterpret_cast<std::uint8_t*>(packet.data() + header_size);
    std::size_t output_length{};
    const auto ok = EVP_AEAD_CTX_seal(&(*context)->context,
        plaintext, &output_length, plaintext_size + keys.tag_len,
        nonce.data(), nonce.size(), plaintext, plaintext_size,
        reinterpret_cast<const std::uint8_t*>(packet.data()), header_size);
    if (ok != 1)
    {
        packet.resize(header_size);
        return std::unexpected(make_ssl_error());
    }
    packet.resize(header_size + output_length);
    return {};
}

auto open_payload(const quic_level_keys& keys,
    std::span<const std::byte> protected_payload,
    std::span<const std::byte> header, std::uint64_t packet_number,
    std::uint32_t path_id)
    -> std::expected<std::vector<std::byte>, std::error_code>
{
    if (!keys.valid() || keys.aead == nullptr || keys.aead_key.empty() ||
        keys.aead_iv.size() != 12 || protected_payload.size() < keys.tag_len)
    {
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }
    if (packet_number > ((std::uint64_t{1} << 62) - 1))
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    const auto nonce = detail::build_nonce(keys.aead_iv, packet_number, path_id);
    auto context = aead_context_for(keys);
    if (!context)
        return std::unexpected(context.error());
    std::vector<std::byte> output(protected_payload.size() - keys.tag_len);
    std::size_t output_length{};
    const auto ok = EVP_AEAD_CTX_open(&(*context)->context,
        reinterpret_cast<std::uint8_t*>(output.data()), &output_length, output.size(),
        nonce.data(), nonce.size(),
        reinterpret_cast<const std::uint8_t*>(protected_payload.data()), protected_payload.size(),
        reinterpret_cast<const std::uint8_t*>(header.data()), header.size());
    if (ok != 1)
        return std::unexpected(make_ssl_error());
    output.resize(output_length);
    return output;
}

auto open_payload_in_place(const quic_level_keys& keys,
    std::span<std::byte> packet, std::size_t payload_offset,
    std::span<const std::byte> header, std::uint64_t packet_number,
    std::uint32_t path_id)
    -> std::expected<std::span<std::byte>, std::error_code>
{
    if (!keys.valid() || keys.aead == nullptr || keys.aead_key.empty() ||
        keys.aead_iv.size() != 12 || payload_offset > packet.size() ||
        packet.size() - payload_offset < keys.tag_len)
    {
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }
    if (packet_number > ((std::uint64_t{1} << 62) - 1))
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    const auto nonce = detail::build_nonce(keys.aead_iv, packet_number, path_id);
    auto context = aead_context_for(keys);
    if (!context)
        return std::unexpected(context.error());
    // Exactly equal in/out pointers are BoringSSL's documented in-place form,
    // so the ciphertext region is overwritten by the plaintext.
    auto* const plaintext = reinterpret_cast<std::uint8_t*>(packet.data() + payload_offset);
    const auto ciphertext_size = packet.size() - payload_offset;
    std::size_t output_length{};
    const auto ok = EVP_AEAD_CTX_open(&(*context)->context,
        plaintext, &output_length, ciphertext_size - keys.tag_len,
        nonce.data(), nonce.size(), plaintext, ciphertext_size,
        reinterpret_cast<const std::uint8_t*>(header.data()), header.size());
    if (ok != 1)
        return std::unexpected(make_ssl_error());
    return packet.subspan(payload_offset, output_length);
}

auto quic_tls_session::encrypt_packet(
    std::span<const std::byte> payload,
    std::span<const std::byte> header,
    encryption_level level,
    std::uint64_t packet_number)
    -> std::expected<std::pair<std::vector<std::byte>, std::array<std::byte, 16>>, std::error_code>
{
    const auto& keys = write_keys_[level_index(level)];
    if (!keys.valid())
    {
        return std::unexpected(
            std::make_error_code(std::errc::operation_not_permitted));
    }

    const auto* aead = static_cast<const EVP_AEAD*>(keys.aead);
    const auto nonce = detail::build_nonce(keys.aead_iv, packet_number, 0);

    EVP_AEAD_CTX ctx;
    if (EVP_AEAD_CTX_init(
            &ctx, aead, keys.aead_key.data(), keys.aead_key.size(),
            keys.tag_len, nullptr) != 1)
    {
        return std::unexpected(make_ssl_error());
    }

    std::vector<std::byte> out(payload.size() + keys.tag_len);
    std::size_t out_len = 0;

    const int ok = EVP_AEAD_CTX_seal(
        &ctx,
        reinterpret_cast<std::uint8_t*>(out.data()), &out_len, out.size(),
        nonce.data(), nonce.size(),
        reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size(),
        reinterpret_cast<const std::uint8_t*>(header.data()), header.size());

    EVP_AEAD_CTX_cleanup(&ctx);

    if (ok != 1)
    {
        return std::unexpected(make_ssl_error());
    }

    out.resize(out_len);

    // The AEAD tag is appended to the ciphertext; also surface it
    // separately for callers that track it explicitly.
    std::array<std::byte, 16> tag{};
    const std::size_t tag_copy = std::min<std::size_t>(keys.tag_len, 16);
    std::memcpy(tag.data(), out.data() + out_len - keys.tag_len, tag_copy);

    return std::pair{std::move(out), tag};
}

auto quic_tls_session::encrypt_packet(
    std::span<const std::byte> payload,
    encryption_level level)
    -> std::expected<std::pair<std::vector<std::byte>, std::array<std::byte, 16>>, std::error_code>
{
    const auto idx = level_index(level);
    const auto pn = send_pn_[idx]++;
    return encrypt_packet(payload, {}, level, pn);
}

auto quic_tls_session::decrypt_packet(
    std::span<const std::byte> protected_payload,
    std::span<const std::byte> header,
    encryption_level level,
    std::uint64_t packet_number)
    -> std::expected<std::vector<std::byte>, std::error_code>
{
    const auto& keys = read_keys_[level_index(level)];
    if (!keys.valid())
    {
        return std::unexpected(
            std::make_error_code(std::errc::operation_not_permitted));
    }

    if (protected_payload.size() < keys.tag_len)
    {
        return std::unexpected(
            std::make_error_code(std::errc::bad_message));
    }

    const auto* aead = static_cast<const EVP_AEAD*>(keys.aead);
    const auto nonce = detail::build_nonce(keys.aead_iv, packet_number, 0);

    EVP_AEAD_CTX ctx;
    if (EVP_AEAD_CTX_init(
            &ctx, aead, keys.aead_key.data(), keys.aead_key.size(),
            keys.tag_len, nullptr) != 1)
    {
        return std::unexpected(make_ssl_error());
    }

    std::vector<std::byte> out(protected_payload.size());
    std::size_t out_len = 0;

    const int ok = EVP_AEAD_CTX_open(
        &ctx,
        reinterpret_cast<std::uint8_t*>(out.data()), &out_len, out.size(),
        nonce.data(), nonce.size(),
        reinterpret_cast<const std::uint8_t*>(protected_payload.data()),
        protected_payload.size(),
        reinterpret_cast<const std::uint8_t*>(header.data()), header.size());

    EVP_AEAD_CTX_cleanup(&ctx);

    if (ok != 1)
    {
        // Authentication failed: treat as a protocol/crypto error.
        ERR_clear_error();
        return std::unexpected(
            std::make_error_code(std::errc::bad_message));
    }

    out.resize(out_len);
    return out;
}

auto quic_tls_session::decrypt_packet(
    std::span<const std::byte> protected_payload,
    encryption_level level)
    -> std::expected<std::vector<std::byte>, std::error_code>
{
    // Counter-based overload: peek at the next expected packet number but
    // only advance it on successful authentication.
    const auto idx = level_index(level);
    const auto pn = recv_pn_[idx];

    auto result = decrypt_packet(protected_payload, {}, level, pn);
    if (result)
    {
        ++recv_pn_[idx];
    }
    return result;
}

// =============================================================================
// Transport Parameters Encoding/Decoding (RFC 9000 §7.4)
// =============================================================================

namespace detail {

    /// Encode a transport parameter as (varint type, varint length, value)
    [[nodiscard]] inline auto encode_transport_parameter(
        std::uint64_t param_type,
        std::span<const std::byte> value)
        -> std::vector<std::byte>
    {
        std::vector<std::byte> result = encode_varint_vec(param_type);

        auto len_bytes = encode_varint_vec(value.size());
        result.insert(result.end(), len_bytes.begin(), len_bytes.end());
        result.insert(result.end(), value.begin(), value.end());

        return result;
    }

    /// Decode a single transport parameter; returns bytes consumed
    [[nodiscard]] inline auto decode_transport_parameter(
        std::span<const std::byte> data,
        std::uint64_t& param_type,
        std::span<const std::byte>& param_value)
        -> std::expected<std::size_t, std::error_code>
    {
        std::size_t offset = 0;

        // Decode parameter type
        auto type_result = decode_varint_view(data.subspan(offset));
        if (!type_result)
        {
            return std::unexpected(type_result.error());
        }
        param_type = type_result->first;
        offset += type_result->second;

        // Decode value length
        auto len_result = decode_varint_view(data.subspan(offset));
        if (!len_result)
        {
            return std::unexpected(len_result.error());
        }

        const auto value_len = static_cast<std::size_t>(len_result->first);
        offset += len_result->second;

        if (offset + value_len > data.size())
        {
            return std::unexpected(
                std::make_error_code(std::errc::protocol_error));
        }
        param_value = data.subspan(offset, value_len);
        offset += value_len;

        return offset;
    }

} // namespace detail

auto quic_tls_session::encode_transport_params()
    -> std::expected<std::vector<std::byte>, std::error_code>
{
    std::vector<std::byte> result;

    const auto append_varint = [&result](std::uint64_t type, std::uint64_t value)
    {
        const auto bytes = detail::encode_varint_vec(value);
        auto encoded = detail::encode_transport_parameter(
            type, std::span<const std::byte>(bytes));
        result.insert(result.end(), encoded.begin(), encoded.end());
    };

    // RFC 9000 §18: every integer transport-parameter value is a QUIC
    // variable-length integer, never a fixed-width network integer.
    append_varint(0x01, static_cast<std::uint64_t>(sent_params_.idle_timeout.count()));
    append_varint(0x03, sent_params_.max_udp_payload_size);
    append_varint(0x04, sent_params_.initial_max_data);
    append_varint(0x05, sent_params_.initial_max_stream_data_bidi_local);
    append_varint(0x06, sent_params_.initial_max_stream_data_bidi_remote);
    append_varint(0x07, sent_params_.initial_max_stream_data_uni);
    append_varint(0x08, sent_params_.initial_max_streams_bidi);
    append_varint(0x09, sent_params_.initial_max_streams_uni);
    append_varint(0x0a, sent_params_.ack_delay_exponent);
    append_varint(0x0b, static_cast<std::uint64_t>(sent_params_.max_ack_delay.count()));
    append_varint(0x0e, sent_params_.active_connection_id_limit);
    if (sent_params_.initial_max_path_id)
        append_varint(multipath_initial_max_path_id_parameter,
            *sent_params_.initial_max_path_id);
    if (sent_params_.max_datagram_frame_size != 0U)
        append_varint(0x20, sent_params_.max_datagram_frame_size);

    const auto append_cid = [&result](std::uint64_t type, const connection_id& cid)
    {
        auto encoded = detail::encode_transport_parameter(type,
            std::span<const std::byte>{cid.data(), cid.size()});
        result.insert(result.end(), encoded.begin(), encoded.end());
    };
    if (sent_params_.original_destination_connection_id)
        append_cid(0x00, *sent_params_.original_destination_connection_id);
    if (sent_params_.initial_source_connection_id)
        append_cid(0x0f, *sent_params_.initial_source_connection_id);
    if (sent_params_.retry_source_connection_id)
        append_cid(0x10, *sent_params_.retry_source_connection_id);

    // Disable Active Migration
    if (sent_params_.disable_active_migration)
    {
        auto encoded = detail::encode_transport_parameter(0x0c, {});
        result.insert(result.end(), encoded.begin(), encoded.end());
    }

    // ALPN and SNI are TLS extensions, not QUIC transport parameters.

    return result;
}

auto quic_tls_session::decode_transport_params(
    std::span<const std::byte> encoded)
    -> std::expected<void, std::error_code>
{
    std::size_t offset = 0;
    std::set<std::uint64_t> seen;

    while (offset < encoded.size())
    {
        std::uint64_t param_type = 0;
        std::span<const std::byte> param_value;

        auto result = detail::decode_transport_parameter(
            encoded.subspan(offset), param_type, param_value);
        if (!result)
        {
            return std::unexpected(result.error());
        }
        offset += *result;
        if (!seen.insert(param_type).second)
            return std::unexpected(make_error_code(quic_errc::transport_parameter_error));

        const auto read_varint = [&param_value]() -> std::expected<std::uint64_t, std::error_code>
        {
            const auto decoded = detail::decode_varint_view(param_value);
            if (!decoded || decoded->second != param_value.size())
                return std::unexpected(make_error_code(quic_errc::transport_parameter_error));
            return decoded->first;
        };

        const auto assign_varint = [&read_varint](std::uint64_t& destination)
            -> std::expected<void, std::error_code>
        {
            auto value = read_varint();
            if (!value)
                return std::unexpected(value.error());
            destination = *value;
            return {};
        };

        switch (param_type)
        {
        case 0x01: // max_idle_timeout
        {
            auto timeout = read_varint();
            if (!timeout)
                return std::unexpected(timeout.error());
            received_params_.idle_timeout = std::chrono::milliseconds(*timeout);
            break;
        }

        case 0x03: // max_udp_payload_size
            if (auto value = assign_varint(received_params_.max_udp_payload_size); !value)
                return std::unexpected(value.error());
            break;

        case 0x04: // initial_max_data
            if (auto value = assign_varint(received_params_.initial_max_data); !value)
                return std::unexpected(value.error());
            break;

        case 0x05: // initial_max_stream_data_bidi_local
            if (auto value = assign_varint(received_params_.initial_max_stream_data_bidi_local); !value)
                return std::unexpected(value.error());
            break;

        case 0x06: // initial_max_stream_data_bidi_remote
            if (auto value = assign_varint(received_params_.initial_max_stream_data_bidi_remote); !value)
                return std::unexpected(value.error());
            break;

        case 0x07: // initial_max_stream_data_uni
            if (auto value = assign_varint(received_params_.initial_max_stream_data_uni); !value)
                return std::unexpected(value.error());
            break;

        case 0x08: // initial_max_streams_bidi
            if (auto value = assign_varint(received_params_.initial_max_streams_bidi); !value)
                return std::unexpected(value.error());
            break;

        case 0x09: // initial_max_streams_uni
            if (auto value = assign_varint(received_params_.initial_max_streams_uni); !value)
                return std::unexpected(value.error());
            break;

        case 0x0a: // ack_delay_exponent
            if (auto value = assign_varint(received_params_.ack_delay_exponent); !value)
                return std::unexpected(value.error());
            break;

        case 0x0b: // max_ack_delay
        {
            auto delay = read_varint();
            if (!delay)
                return std::unexpected(delay.error());
            received_params_.max_ack_delay = std::chrono::milliseconds(*delay);
            break;
        }

        case 0x0e: // active_connection_id_limit
            if (auto value = assign_varint(received_params_.active_connection_id_limit); !value)
                return std::unexpected(value.error());
            break;

        case multipath_initial_max_path_id_parameter:
        {
            auto value = read_varint();
            if (!value || *value > std::numeric_limits<std::uint32_t>::max())
                return std::unexpected(make_error_code(quic_errc::transport_parameter_error));
            received_params_.initial_max_path_id = static_cast<std::uint32_t>(*value);
            break;
        }

        case 0x20: // max_datagram_frame_size (RFC 9221)
            if (auto value = assign_varint(received_params_.max_datagram_frame_size); !value)
                return std::unexpected(value.error());
            break;

        case 0x0c: // Disable Active Migration
            if (!param_value.empty())
                return std::unexpected(make_error_code(quic_errc::transport_parameter_error));
            received_params_.disable_active_migration = true;
            break;

        case 0x00: // original_destination_connection_id
        case 0x0f: // initial_source_connection_id
        case 0x10: // retry_source_connection_id
        {
            // RFC 9000 permits a zero-length connection ID.  Chromium uses
            // one for the client's Initial source CID, and mirrors that value
            // in the mandatory initial_source_connection_id transport
            // parameter.  Only the server-only Retry/ODCID parameters require
            // a non-empty value in this implementation.
            if (param_value.size() > max_cid_length ||
                (param_value.empty() && param_type != 0x0f))
                return std::unexpected(make_error_code(quic_errc::transport_parameter_error));
            const auto cid = connection_id{param_value};
            if (param_type == 0x00)
                received_params_.original_destination_connection_id = cid;
            else if (param_type == 0x0f)
                received_params_.initial_source_connection_id = cid;
            else
                received_params_.retry_source_connection_id = cid;
            break;
        }

        default:
            // Unknown parameter, skip
            break;
        }
    }

    if (received_params_.max_udp_payload_size < 1200 ||
        received_params_.ack_delay_exponent > 20 ||
        received_params_.active_connection_id_limit < 2)
        return std::unexpected(make_error_code(quic_errc::transport_parameter_error));

    return {};
}

} // namespace cnetmod::quic

    #endif // CNETMOD_ENABLE_QUIC
#endif     // CNETMOD_HAS_SSL
