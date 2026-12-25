module;

#include <cnetmod/config.hpp>

export module cnetmod.protocol.websocket:frame;

import std; // frame API declarations
import :types;

namespace cnetmod::ws {

namespace detail {
    template <bool CheckAscii>
    auto apply_mask_impl(std::span<std::byte> data, std::uint32_t key) noexcept
        -> bool
    {
        auto* p = data.data();
        std::size_t n = data.size();
        const auto wide_key = static_cast<std::uint64_t>(key) |
            (static_cast<std::uint64_t>(key) << 32U);
        std::uint64_t high_bits{};
        while (n >= 32U)
        {
            std::uint64_t v0, v1, v2, v3;
            std::memcpy(&v0, p, 8U);
            std::memcpy(&v1, p + 8U, 8U);
            std::memcpy(&v2, p + 16U, 8U);
            std::memcpy(&v3, p + 24U, 8U);
            v0 ^= wide_key;
            v1 ^= wide_key;
            v2 ^= wide_key;
            v3 ^= wide_key;
            if constexpr (CheckAscii)
                high_bits |= (v0 | v1 | v2 | v3);
            std::memcpy(p, &v0, 8U);
            std::memcpy(p + 8U, &v1, 8U);
            std::memcpy(p + 16U, &v2, 8U);
            std::memcpy(p + 24U, &v3, 8U);
            p += 32U;
            n -= 32U;
        }
        while (n >= 8U)
        {
            std::uint64_t value;
            std::memcpy(&value, p, 8U);
            value ^= wide_key;
            if constexpr (CheckAscii)
                high_bits |= value;
            std::memcpy(p, &value, 8U);
            p += 8U;
            n -= 8U;
        }
        if (n >= 4U)
        {
            std::uint32_t value;
            std::memcpy(&value, p, 4U);
            value ^= key;
            if constexpr (CheckAscii)
                high_bits |= value;
            std::memcpy(p, &value, 4U);
            p += 4U;
            n -= 4U;
        }
        const auto* mask = reinterpret_cast<const std::byte*>(&key);
        for (std::size_t i = 0; i < n; ++i)
        {
            p[i] ^= mask[i & 3U];
            if constexpr (CheckAscii)
                high_bits |= std::to_integer<std::uint8_t>(p[i]);
        }
        if constexpr (CheckAscii)
            return (high_bits & 0x8080808080808080ULL) == 0ULL;
        return false;
    }
} // namespace detail

export auto parse_frame_header(std::span<const std::byte> data)
    -> std::expected<std::pair<frame_header, std::size_t>, std::error_code>;
export void apply_mask(std::span<std::byte> data, std::uint32_t key) noexcept;
export void build_frame_into(std::vector<std::byte>& frame, opcode op,
    std::span<const std::byte> payload, bool mask,
    bool fin = true);
export void append_frame_into(std::vector<std::byte>& frames, opcode op,
    std::span<const std::byte> payload, bool mask, bool fin = true);
export auto build_frame(opcode op, std::span<const std::byte> payload,
    bool mask, bool fin = true) -> std::vector<std::byte>;
export auto build_close_frame(std::uint16_t code, std::string_view reason,
    bool mask) -> std::vector<std::byte>;

} // namespace cnetmod::ws
