module cnetmod.protocol.redis;

import :request;
import std;

namespace cnetmod::redis::detail {

void add_separator(std::string& payload)
{
    payload.append("\r\n");
}

void add_header(std::string& payload, resp3_type type, std::size_t size)
{
    char buf[32];
    buf[0] = to_code(type);
    const auto [end, ec] = std::to_chars(buf + 1, buf + sizeof(buf) - 2, size);
    if (ec == std::errc{})
    {
        end[0] = '\r';
        end[1] = '\n';
        payload.append(buf, static_cast<std::size_t>((end + 2) - buf));
        return;
    }
    payload += to_code(type);
    std::format_to(std::back_inserter(payload), "{}", size);
    add_separator(payload);
}

void add_bulk(std::string& payload, std::string_view data)
{
    char buf[32];
    buf[0] = '$';
    const auto [end, ec] = std::to_chars(buf + 1, buf + sizeof(buf) - 2, data.size());
    if (ec == std::errc{})
    {
        end[0] = '\r';
        end[1] = '\n';
        const auto header_len = static_cast<std::size_t>((end + 2) - buf);
        payload.reserve(payload.size() + header_len + data.size() + 2U);
        payload.append(buf, header_len);
        payload.append(data);
        payload.append("\r\n", 2U);
        return;
    }
    payload += '$';
    std::format_to(std::back_inserter(payload), "{}", data.size());
    add_separator(payload);
    payload.append(data);
    add_separator(payload);
}

void serialize_one(std::string& payload, std::string_view value)
{
    add_bulk(payload, value);
}

void serialize_one(std::string& payload, const std::string& value)
{
    add_bulk(payload, value);
}

void serialize_one(std::string& payload, const char* value)
{
    add_bulk(payload, std::string_view(value));
}

} // namespace cnetmod::redis::detail

namespace cnetmod::redis {

auto request::push(std::span<const std::string> arguments) -> bool
{
    if (arguments.empty())
        return false;
    std::size_t estimated = 16U;
    for (const auto& argument : arguments)
        estimated += argument.size() + 16U;
    payload_.reserve(payload_.size() + estimated);
    detail::add_header(payload_, resp3_type::array, arguments.size());
    for (const auto& argument : arguments)
        detail::add_bulk(payload_, argument);
    ++commands_;
    return true;
}

auto request::payload() const noexcept -> std::string_view
{
    return payload_;
}

auto request::size() const noexcept -> std::size_t
{
    return commands_;
}

auto request::empty() const noexcept -> bool
{
    return commands_ == 0;
}

void request::clear()
{
    payload_.clear();
    commands_ = 0;
}

void request::reserve(std::size_t size)
{
    payload_.reserve(size);
}

} // namespace cnetmod::redis
