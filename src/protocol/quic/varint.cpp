module;

#include <cnetmod/config.hpp>

module cnetmod.protocol.quic;

import std;
import :varint;

namespace cnetmod::quic {

auto encode_varint(std::uint64_t value)
    -> std::expected<std::pair<std::array<std::byte, 8>, std::size_t>,
        std::error_code>
{
    std::array<std::byte, 8> result{};
    const auto written = encode_varint_to(value, result);
    if (!written)
        return std::unexpected(written.error());
    return std::pair{result, *written};
}

} // namespace cnetmod::quic
