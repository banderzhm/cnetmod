module cnetmod.protocol.http.v2.frame;

import std;

namespace cnetmod::http::v2 {
auto decode_frame_header(std::span<const std::byte> input)
    -> std::expected<frame_header, std::error_code>
{
    if (input.size() < frame_header_size)
        return std::unexpected(std::make_error_code(std::errc::message_size));
    std::uint32_t w0{};
    std::uint32_t w1{};
    std::memcpy(&w0, input.data(), 4U);
    std::memcpy(&w1, input.data() + 5U, 4U);
    if constexpr (std::endian::native == std::endian::little)
    {
        w0 = std::byteswap(w0);
        w1 = std::byteswap(w1);
    }
    frame_header header{};
    header.length = w0 >> 8U;
    header.type = static_cast<frame_type>(w0 & 0xffU);
    header.flags = std::to_integer<std::uint8_t>(input[4]);
    header.stream_id = w1 & 0x7fff'ffffU;
    if (header.length > max_frame_payload)
        return std::unexpected(std::make_error_code(std::errc::message_size));
    return header;
}

auto encode_frame_header(frame_header header)
    -> std::array<std::byte, frame_header_size>
{
    header.length = std::min(header.length, max_frame_payload);
    header.stream_id &= 0x7fff'ffffU;
    return {
        static_cast<std::byte>(header.length >> 16),
        static_cast<std::byte>(header.length >> 8),
        static_cast<std::byte>(header.length),
        static_cast<std::byte>(header.type),
        static_cast<std::byte>(header.flags),
        static_cast<std::byte>(header.stream_id >> 24),
        static_cast<std::byte>(header.stream_id >> 16),
        static_cast<std::byte>(header.stream_id >> 8),
        static_cast<std::byte>(header.stream_id),
    };
}
} // namespace cnetmod::http::v2