module cnetmod.protocol.http.v2.header_compression;

import std;
import cnetmod.protocol.http.v2.huffman;

namespace cnetmod::http::v2 {
namespace {
    struct static_entry
    {
        std::string_view name;
        std::string_view value;
    };

    constexpr static_entry static_table[] = {
        {},
        {":authority", ""},
        {":method", "GET"},
        {":method", "POST"},
        {":path", "/"},
        {":path", "/index.html"},
        {":scheme", "http"},
        {":scheme", "https"},
        {":status", "200"},
        {":status", "204"},
        {":status", "206"},
        {":status", "304"},
        {":status", "400"},
        {":status", "404"},
        {":status", "500"},
        {"accept-charset", ""},
        {"accept-encoding", "gzip, deflate"},
        {"accept-language", ""},
        {"accept-ranges", ""},
        {"accept", ""},
        {"access-control-allow-origin", ""},
        {"age", ""},
        {"allow", ""},
        {"authorization", ""},
        {"cache-control", ""},
        {"content-disposition", ""},
        {"content-encoding", ""},
        {"content-language", ""},
        {"content-length", ""},
        {"content-location", ""},
        {"content-range", ""},
        {"content-type", ""},
        {"cookie", ""},
        {"date", ""},
        {"etag", ""},
        {"expect", ""},
        {"expires", ""},
        {"from", ""},
        {"host", ""},
        {"if-match", ""},
        {"if-modified-since", ""},
        {"if-none-match", ""},
        {"if-range", ""},
        {"if-unmodified-since", ""},
        {"last-modified", ""},
        {"link", ""},
        {"location", ""},
        {"max-forwards", ""},
        {"proxy-authenticate", ""},
        {"proxy-authorization", ""},
        {"range", ""},
        {"referer", ""},
        {"refresh", ""},
        {"retry-after", ""},
        {"server", ""},
        {"set-cookie", ""},
        {"strict-transport-security", ""},
        {"transfer-encoding", ""},
        {"user-agent", ""},
        {"vary", ""},
        {"via", ""},
        {"www-authenticate", ""},
    };

    struct static_lookup
    {
        std::uint32_t index{};
        bool known_name{};
    };

    auto common_static_index(std::string_view name, std::string_view value,
        bool exact) noexcept -> static_lookup
    {
        if (name == ":method")
        {
            if (!exact || value == "GET")
                return {2, true};
            return {value == "POST" ? 3U : 0U, true};
        }
        if (name == ":path")
        {
            if (!exact || value == "/")
                return {4, true};
            return {value == "/index.html" ? 5U : 0U, true};
        }
        if (name == ":scheme")
        {
            if (!exact || value == "http")
                return {6, true};
            return {value == "https" ? 7U : 0U, true};
        }
        if (name == ":status")
        {
            if (!exact || value == "200")
                return {8, true};
            if (value == "204")
                return {9, true};
            if (value == "206")
                return {10, true};
            if (value == "304")
                return {11, true};
            if (value == "400")
                return {12, true};
            if (value == "404")
                return {13, true};
            return {value == "500" ? 14U : 0U, true};
        }
        if (name == ":authority")
            return {exact && !value.empty() ? 0U : 1U, true};
        if (name == "content-length")
            return {exact && !value.empty() ? 0U : 28U, true};
        if (name == "content-type")
            return {exact && !value.empty() ? 0U : 31U, true};
        if (name == "host")
            return {exact && !value.empty() ? 0U : 38U, true};
        if (name == "user-agent")
            return {exact && !value.empty() ? 0U : 58U, true};
        return {};
    }

    void encode_integer(std::vector<std::byte>& out, std::uint32_t value,
        unsigned prefix, std::uint8_t head = 0)
    {
        const auto mask = (1u << prefix) - 1u;
        if (value < mask)
        {
            out.push_back(static_cast<std::byte>(head | value));
            return;
        }
        out.push_back(static_cast<std::byte>(head | mask));
        for (value -= mask; value >= 128; value >>= 7)
            out.push_back(static_cast<std::byte>((value & 0x7f) | 0x80));
        out.push_back(static_cast<std::byte>(value));
    }

    auto decode_integer(std::span<const std::byte> input, std::size_t& offset,
        unsigned prefix) -> std::optional<std::uint32_t>
    {
        if (offset == input.size())
            return std::nullopt;
        const auto mask = (1u << prefix) - 1u;
        auto value =
            std::uint32_t{std::to_integer<std::uint8_t>(input[offset++]) & mask};
        if (value < mask)
            return value;
        unsigned shift = 0;
        while (offset < input.size() && shift <= 28)
        {
            const auto byte = std::to_integer<std::uint8_t>(input[offset++]);
            if (shift == 28 && byte > 0x7f)
                return std::nullopt;
            value += static_cast<std::uint32_t>(byte & 0x7f) << shift;
            if (!(byte & 0x80))
                return value;
            shift += 7;
        }
        return std::nullopt;
    }

    void encode_string(std::vector<std::byte>& out, std::string_view value,
        std::vector<std::byte>& scratch)
    {
        huffman_encode(value, scratch);
        if (scratch.size() < value.size())
        {
            encode_integer(out, static_cast<std::uint32_t>(scratch.size()), 7, 0x80);
            out.insert(out.end(), scratch.begin(), scratch.end());
            return;
        }
        encode_integer(out, static_cast<std::uint32_t>(value.size()), 7);
        const auto bytes = std::as_bytes(std::span{value.data(), value.size()});
        out.insert(out.end(), bytes.begin(), bytes.end());
    }

    auto decode_string(std::span<const std::byte> input, std::size_t& offset,
        std::string& output) -> bool
    {
        if (offset == input.size())
            return false;
        const bool huffman =
            (std::to_integer<std::uint8_t>(input[offset]) & 0x80) != 0;
        auto size = decode_integer(input, offset, 7);
        if (!size || *size > input.size() - offset)
            return false;
        const auto value = input.subspan(offset, *size);
        offset += *size;
        if (huffman)
        {
            return huffman_decode(value, output).has_value();
        }
        output.assign(reinterpret_cast<const char*>(value.data()), value.size());
        return true;
    }

    [[nodiscard]] auto hash_hpack_block(std::span<const std::byte> block) noexcept
        -> std::uint64_t
    {
        std::uint64_t h = 0x9e3779b97f4a7c15ULL ^ (block.size() * 0xbf58476d1ce4e5b9ULL);
        const auto* p = block.data();
        std::size_t rem = block.size();
        while (rem >= 8U)
        {
            std::uint64_t w{};
            std::memcpy(&w, p, 8U);
            h ^= w;
            h *= 0x94d049bb133111ebULL;
            h ^= h >> 31U;
            p += 8U;
            rem -= 8U;
        }
        if (rem != 0U)
        {
            std::uint64_t tail = 0;
            std::memcpy(&tail, p, rem);
            h ^= tail;
            h *= 0x94d049bb133111ebULL;
            h ^= h >> 31U;
        }
        return h;
    }
} // namespace

header_compression::header_compression(std::size_t limit)
    : dynamic_table_limit_(limit) {}

void header_compression::evict()
{
    while (dynamic_table_bytes_ > dynamic_table_limit_ &&
        !dynamic_table_.empty())
    {
        const auto& item = dynamic_table_.back();
        dynamic_table_bytes_ -= item.name.size() + item.value.size() + 32;
        dynamic_table_.pop_back();
    }
}

void header_compression::insert(entry item)
{
    clear_decoded_cache();
    const auto bytes = item.name.size() + item.value.size() + 32;
    if (bytes > dynamic_table_limit_)
    {
        dynamic_table_.clear();
        dynamic_table_bytes_ = 0;
        return;
    }
    dynamic_table_.push_front(std::move(item));
    dynamic_table_bytes_ += bytes;
    evict();
}

auto header_compression::at(std::uint32_t index) const
    -> std::optional<entry_view>
{
    if (index > 0 && index < std::size(static_table))
        return entry_view{static_table[index].name, static_table[index].value};
    const auto dynamic =
        static_cast<std::size_t>(index) - std::size(static_table);
    if (index >= std::size(static_table) && dynamic < dynamic_table_.size())
        return entry_view{
            dynamic_table_[dynamic].name, dynamic_table_[dynamic].value};
    return std::nullopt;
}

auto header_compression::find(std::string_view name, std::string_view value,
    bool exact) const -> std::uint32_t
{
    const auto common = common_static_index(name, value, exact);
    if (common.index != 0)
        return common.index;
    for (std::size_t i = 0; i < dynamic_table_.size(); ++i)
        if (dynamic_table_[i].name == name &&
            (!exact || dynamic_table_[i].value == value))
            return static_cast<std::uint32_t>(std::size(static_table) + i);
    // Repeated application fields normally live in the connection's small
    // dynamic table. Avoid scanning all 61 static entries on every trailer.
    if (!common.known_name)
        for (std::uint32_t i = 1; i < std::size(static_table); ++i)
            if (static_table[i].name == name &&
                (!exact || static_table[i].value == value))
                return i;
    return 0;
}

void header_compression::set_dynamic_table_limit(std::size_t bytes)
{
    clear_decoded_cache();
    dynamic_table_limit_ = bytes;
    evict();
}

auto header_compression::dynamic_table_limit() const noexcept -> std::size_t
{
    return dynamic_table_limit_;
}

void header_compression::record_indexed_field(std::string_view name,
    std::string_view value)
{
    insert({std::string(name), std::string(value)});
}

auto header_compression::decode(std::span<const std::byte> block)
    -> std::expected<std::vector<header_field>, std::error_code>
{
    std::vector<header_field> result;
    if (auto decoded = decode(block, result); !decoded)
        return std::unexpected(decoded.error());
    return result;
}

template <typename Container>
auto header_compression::decode_into(std::span<const std::byte> block,
    Container& output)
    -> std::expected<void, std::error_code>
{
    if (decoded_cache_any_ && !block.empty() && block.size() <= 512U)
    {
        const auto h = hash_hpack_block(block);
        const auto set = static_cast<std::size_t>(h & (decoded_cache_sets - 1U));
        const auto base = set * 2U;
        for (std::size_t way = 0; way < 2U; ++way)
        {
            const auto& slot = decoded_cache_[base + way];
            if (slot.hash == h && slot.block.size() == block.size() &&
                std::memcmp(slot.block.data(), block.data(), block.size()) == 0)
            {
                if (way == 0U)
                    decoded_cache_lru_ |= (1U << set);
                else
                    decoded_cache_lru_ &= ~(1U << set);
                output.resize(slot.fields.size());
                for (std::size_t i = 0; i < slot.fields.size(); ++i)
                {
                    output[i].name.assign(slot.fields[i].name);
                    output[i].value.assign(slot.fields[i].value);
                    output[i].sensitive = slot.fields[i].sensitive;
                }
                return {};
            }
        }
    }
    // Header blocks are measured in encoded bytes, not field count. Reserving
    // one element per byte substantially over-allocates the ordinary 4-8 field
    // request. Eight covers the common request while retaining capacity in the
    // connection-local header pool for later streams.
    if (output.capacity() < 8U)
        output.reserve(8U);
    std::size_t output_size{};
    const auto next_field = [&]() -> header_field&
    {
        if (output_size == output.size())
            output.emplace_back();
        return output[output_size++];
    };
    std::size_t offset = 0;
    bool can_resize = true;
    bool changes_table = false;
    while (offset < block.size())
    {
        const auto first = std::to_integer<std::uint8_t>(block[offset]);
        if (first & 0x80)
        {
            can_resize = false;
            auto index = decode_integer(block, offset, 7);
            auto value = index ? at(*index) : std::nullopt;
            if (!value)
                return std::unexpected(std::make_error_code(std::errc::protocol_error));
            auto& field = next_field();
            field.name.assign(value->name);
            field.value.assign(value->value);
            field.sensitive = false;
            continue;
        }
        if ((first & 0xe0) == 0x20)
        {
            changes_table = true;
            if (!can_resize)
                return std::unexpected(std::make_error_code(std::errc::protocol_error));
            auto size = decode_integer(block, offset, 5);
            if (!size)
                return std::unexpected(std::make_error_code(std::errc::protocol_error));
            set_dynamic_table_limit(*size);
            continue;
        }
        can_resize = false;
        const bool incremental = (first & 0xc0) == 0x40;
        changes_table = changes_table || incremental;
        const bool sensitive = (first & 0xf0) == 0x10;
        auto index = decode_integer(block, offset, incremental ? 6 : 4);
        if (!index)
            return std::unexpected(std::make_error_code(std::errc::protocol_error));
        auto& field = next_field();
        if (*index)
        {
            auto value = at(*index);
            if (!value)
                return std::unexpected(std::make_error_code(std::errc::protocol_error));
            field.name.assign(value->name);
        }
        else
        {
            if (!decode_string(block, offset, field.name) ||
                field.name.empty())
                return std::unexpected(std::make_error_code(std::errc::protocol_error));
        }
        if (!decode_string(block, offset, field.value))
            return std::unexpected(std::make_error_code(std::errc::protocol_error));
        field.sensitive = sensitive;
        if (incremental)
            insert({field.name, field.value});
    }
    output.resize(output_size);
    if (!changes_table)
        remember_decoded_block(block, {output.data(), output.size()});
    return {};
}

void header_compression::remember_decoded_block(std::span<const std::byte> block,
    std::span<const header_field> fields)
{
    // A single bounded entry per connection direction. Stateful blocks must
    // always execute their table operations; insert/resize invalidates this
    // memo so dynamic indices can never refer to a previous table generation.
    if (block.empty() || block.size() > 512 || fields.size() > 16)
        return;
    std::size_t bytes{};
    for (const auto& field : fields)
    {
        if (field.sensitive)
            return;
        const auto nlen = field.name.size();
        if (nlen == 6U || nlen == 10U || nlen == 13U || nlen == 19U)
        {
            const auto equals_ascii = [&](std::string_view name)
            {
                return std::ranges::equal(field.name, name, [](unsigned char a, unsigned char b)
                    {
                        return (a >= 'A' && a <= 'Z' ? a + ('a' - 'A') : a) == b;
                    });
            };
            if ((nlen == 6U && equals_ascii("cookie")) ||
                (nlen == 10U && equals_ascii("set-cookie")) ||
                (nlen == 13U && equals_ascii("authorization")) ||
                (nlen == 19U && equals_ascii("proxy-authorization")))
                return;
        }
        if (nlen > 4096 - bytes)
            return;
        bytes += nlen;
        if (field.value.size() > 4096 - bytes)
            return;
        bytes += field.value.size();
    }
    const auto h = hash_hpack_block(block);
    const auto set = static_cast<std::size_t>(h & (decoded_cache_sets - 1U));
    const auto base = set * 2U;
    std::size_t victim = 0U;
    if (decoded_cache_[base].block.empty() ||
        (decoded_cache_[base].hash == h &&
         decoded_cache_[base].block.size() == block.size() &&
         std::memcmp(decoded_cache_[base].block.data(), block.data(), block.size()) == 0))
    {
        victim = 0U;
    }
    else if (decoded_cache_[base + 1U].block.empty() ||
        (decoded_cache_[base + 1U].hash == h &&
         decoded_cache_[base + 1U].block.size() == block.size() &&
         std::memcmp(decoded_cache_[base + 1U].block.data(), block.data(), block.size()) == 0))
    {
        victim = 1U;
    }
    else
    {
        victim = (decoded_cache_lru_ >> set) & 1U;
    }
    if (victim == 0U)
        decoded_cache_lru_ |= (1U << set);
    else
        decoded_cache_lru_ &= ~(1U << set);
    auto& slot = decoded_cache_[base + victim];
    slot.hash = h;
    slot.validated = false;
    slot.fields.resize(fields.size());
    for (std::size_t i = 0; i < fields.size(); ++i)
    {
        slot.fields[i].name.assign(fields[i].name);
        slot.fields[i].value.assign(fields[i].value);
        slot.fields[i].sensitive = fields[i].sensitive;
    }
    slot.block.assign(block.begin(), block.end());
    decoded_cache_any_ = true;
}

void header_compression::clear_decoded_cache() noexcept
{
    if (!decoded_cache_any_)
        return;
    for (auto& slot : decoded_cache_)
    {
        slot.hash = 0;
        slot.validated = false;
        slot.block.clear();
        slot.fields.clear();
    }
    decoded_cache_lru_ = 0U;
    decoded_cache_any_ = false;
}

auto header_compression::decode_or_borrow(std::span<const std::byte> block,
    std::vector<header_field>& output,
    const std::vector<header_field>*& borrowed,
    bool& already_validated)
    -> std::expected<void, std::error_code>
{
    borrowed = nullptr;
    already_validated = false;
    if (decoded_cache_any_ && !block.empty() && block.size() <= 512U)
    {
        const auto h = hash_hpack_block(block);
        const auto set = static_cast<std::size_t>(h & (decoded_cache_sets - 1U));
        const auto base = set * 2U;
        for (std::size_t way = 0; way < 2U; ++way)
        {
            const auto& slot = decoded_cache_[base + way];
            if (slot.hash == h && slot.block.size() == block.size() &&
                std::memcmp(slot.block.data(), block.data(), block.size()) == 0)
            {
                if (way == 0U)
                    decoded_cache_lru_ |= (1U << set);
                else
                    decoded_cache_lru_ &= ~(1U << set);
                borrowed = &slot.fields;
                already_validated = slot.validated;
                return {};
            }
        }
    }
    return decode_into(block, output);
}

void header_compression::mark_block_validated(std::span<const std::byte> block) noexcept
{
    if (!decoded_cache_any_ || block.empty() || block.size() > 512U)
        return;
    const auto h = hash_hpack_block(block);
    const auto set = static_cast<std::size_t>(h & (decoded_cache_sets - 1U));
    const auto base = set * 2U;
    for (std::size_t way = 0; way < 2U; ++way)
    {
        auto& slot = decoded_cache_[base + way];
        if (slot.hash == h && slot.block.size() == block.size() &&
            std::memcmp(slot.block.data(), block.data(), block.size()) == 0)
        {
            slot.validated = true;
            return;
        }
    }
}

auto header_compression::decode(std::span<const std::byte> block,
    std::vector<header_field>& output)
    -> std::expected<void, std::error_code>
{
    return decode_into(block, output);
}

auto header_compression::encode(std::span<const header_field> fields)
    -> std::expected<std::vector<std::byte>, std::error_code>
{
    std::vector<std::byte> result;
    if (auto encoded = encode(fields, result); !encoded)
        return std::unexpected(encoded.error());
    return result;
}

auto header_compression::encode(std::span<const header_field> fields,
    std::vector<std::byte>& output)
    -> std::expected<void, std::error_code>
{
    output.clear();
    output.reserve(fields.size() * 16U);
    for (const auto& field : fields)
    {
        if (field.name.empty())
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        if (const auto exact = find(field.name, field.value, true))
        {
            encode_integer(output, exact, 7, 0x80);
            continue;
        }
        // With no dynamic-table capacity the block must not ask the peer to
        // insert either: a shared, connection-independent block cannot shift
        // another encoder's indices. Emit literal-without-indexing instead.
        // Never index high-cardinality fields like content-length: inserting
        // every unique length allocates, mutates the dynamic table, and evicts
        // stable fields (content-type, server, date) that should stay 1-byte hits.
        const auto indexed = dynamic_table_limit_ != 0U &&
            !field.sensitive && field.name != "content-length" &&
            field.name != "authorization" &&
            field.name != "cookie" && field.name != "set-cookie";
        const auto name = find(field.name, {}, false);
        encode_integer(output, name, indexed ? 6 : 4,
            indexed ? 0x40 : (field.sensitive ? 0x10 : 0));
        if (!name)
            encode_string(output, field.name, huffman_scratch_);
        encode_string(output, field.value, huffman_scratch_);
        if (indexed)
            insert({field.name, field.value});
    }
    return {};
}
} // namespace cnetmod::http::v2
