module;

#include <cnetmod/config.hpp>

export module cnetmod.protocol.quic:varint;

import std;

namespace cnetmod::quic {

// =============================================================================
// QUIC Variable-Length Integer (RFC 9000 §16)
// =============================================================================

export inline constexpr auto max_varint_value =
    (std::uint64_t{1} << 62) - 1;

/// Returns encoding size (1, 2, 4, or 8 bytes) without encoding
export constexpr auto varint_size(std::uint64_t value) noexcept -> std::uint8_t
{
    if (value < (std::uint64_t{1} << 6))
        return 1;
    if (value < (std::uint64_t{1} << 14))
        return 2;
    if (value < (std::uint64_t{1} << 30))
        return 4;
    return 8;
}

/// Decode a QUIC varint from a byte span.
/// Returns decoded value and bytes consumed.
export [[nodiscard]] inline auto decode_varint(std::span<const std::byte> data)
    -> std::expected<std::pair<std::uint64_t, std::size_t>, std::error_code>
{
    if (data.empty())
        return std::unexpected(
            std::make_error_code(std::errc::bad_message));

    const auto first = std::to_integer<std::uint8_t>(data[0]);
    const auto prefix = first >> 6U;
    if (prefix == 0U)
        return std::pair{static_cast<std::uint64_t>(first), std::size_t{1}};

    const std::size_t length = std::size_t{1} << prefix;
    if (data.size() < length)
        return std::unexpected(
            std::make_error_code(std::errc::bad_message));

    std::uint64_t value{};
    if (length == 2U)
    {
        std::uint16_t raw{};
        std::memcpy(&raw, data.data(), 2U);
        if constexpr (std::endian::native == std::endian::little)
            raw = std::byteswap(raw);
        value = static_cast<std::uint64_t>(raw & 0x3fffU);
    }
    else if (length == 4U)
    {
        std::uint32_t raw{};
        std::memcpy(&raw, data.data(), 4U);
        if constexpr (std::endian::native == std::endian::little)
            raw = std::byteswap(raw);
        value = static_cast<std::uint64_t>(raw & 0x3fff'ffffU);
    }
    else
    {
        std::uint64_t raw{};
        std::memcpy(&raw, data.data(), 8U);
        if constexpr (std::endian::native == std::endian::little)
            raw = std::byteswap(raw);
        value = raw & 0x3fff'ffff'ffff'ffffULL;
    }

    return std::pair{value, length};
}

/// Encode a QUIC varint into a fixed array.
/// Returns encoded bytes and actual length used.
export [[nodiscard]] auto encode_varint(std::uint64_t value)
    -> std::expected<std::pair<std::array<std::byte, 8>, std::size_t>,
        std::error_code>;

/// Encode a QUIC varint directly into an output buffer.
/// Returns bytes written.
export [[nodiscard]] inline auto encode_varint_to(
    std::uint64_t value, std::span<std::byte> output)
    -> std::expected<std::size_t, std::error_code>
{
    if (value < 64U)
    {
        if (output.empty())
            return std::unexpected(
                std::make_error_code(std::errc::no_buffer_space));
        output[0] = static_cast<std::byte>(value);
        return std::size_t{1};
    }
    if (value < 16384U)
    {
        if (output.size() < 2U)
            return std::unexpected(
                std::make_error_code(std::errc::no_buffer_space));
        std::uint16_t raw = static_cast<std::uint16_t>(0x4000U | value);
        if constexpr (std::endian::native == std::endian::little)
            raw = std::byteswap(raw);
        std::memcpy(output.data(), &raw, 2U);
        return std::size_t{2};
    }
    if (value < (std::uint64_t{1} << 30))
    {
        if (output.size() < 4U)
            return std::unexpected(
                std::make_error_code(std::errc::no_buffer_space));
        std::uint32_t raw = static_cast<std::uint32_t>(0x8000'0000U | value);
        if constexpr (std::endian::native == std::endian::little)
            raw = std::byteswap(raw);
        std::memcpy(output.data(), &raw, 4U);
        return std::size_t{4};
    }
    if (value > max_varint_value)
        return std::unexpected(
            std::make_error_code(std::errc::value_too_large));
    if (output.size() < 8U)
        return std::unexpected(
            std::make_error_code(std::errc::no_buffer_space));
    std::uint64_t raw = 0xc000'0000'0000'0000ULL | value;
    if constexpr (std::endian::native == std::endian::little)
        raw = std::byteswap(raw);
    std::memcpy(output.data(), &raw, 8U);
    return std::size_t{8};
}

} // namespace cnetmod::quic
