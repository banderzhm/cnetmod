export module cnetmod.protocol.http.v2.header_compression;

import std;

export namespace cnetmod::http::v2 {
struct header_field
{
    std::string name;
    std::string value;
    bool sensitive = false;
};

/// RFC 7541 HPACK codec.  One instance is owned by each HTTP/2 direction.
class header_compression
{
public:
    explicit header_compression(std::size_t dynamic_table_limit = 4096);

    [[nodiscard]] auto decode(std::span<const std::byte> block)
        -> std::expected<std::vector<header_field>, std::error_code>;
    [[nodiscard]] auto decode(std::span<const std::byte> block,
        std::vector<header_field>& output)
        -> std::expected<void, std::error_code>;
    /// Decode or return a direct pointer into the connection-local decoded
    /// block cache when `block` is a repeated stateless header block.
    /// When `borrowed != nullptr`, `output` is untouched and `already_validated`
    /// indicates whether `session::validate_headers` already passed on this block.
    [[nodiscard]] auto decode_or_borrow(std::span<const std::byte> block,
        std::vector<header_field>& output,
        const std::vector<header_field>*& borrowed,
        bool& already_validated)
        -> std::expected<void, std::error_code>;
    void mark_block_validated(std::span<const std::byte> block) noexcept;
    [[nodiscard]] auto encode(std::span<const header_field> fields)
        -> std::expected<std::vector<std::byte>, std::error_code>;
    [[nodiscard]] auto encode(std::span<const header_field> fields,
        std::vector<std::byte>& output)
        -> std::expected<void, std::error_code>;

    void set_dynamic_table_limit(std::size_t bytes);
    [[nodiscard]] auto dynamic_table_limit() const noexcept -> std::size_t;
    /// Record an entry that was emitted with incremental indexing on a fast
    /// path so subsequent slow-path encodes stay synchronized with the peer.
    void record_indexed_field(std::string_view name, std::string_view value);

private:
    template <typename Container>
    [[nodiscard]] auto decode_into(std::span<const std::byte> block,
        Container& output) -> std::expected<void, std::error_code>;

    struct entry
    {
        std::string name;
        std::string value;
    };

    struct entry_view
    {
        std::string_view name;
        std::string_view value;
    };

    void evict();
    void insert(entry item);
    [[nodiscard]] auto at(std::uint32_t index) const
        -> std::optional<entry_view>;
    [[nodiscard]] auto find(std::string_view name, std::string_view value,
        bool exact) const -> std::uint32_t;
    void remember_decoded_block(std::span<const std::byte> block,
        std::span<const header_field> fields);
    void clear_decoded_cache() noexcept;
    struct cached_block_entry
    {
        std::uint64_t hash{};
        std::vector<std::byte> block;
        std::vector<header_field> fields;
        bool validated{};
    };
    static constexpr std::size_t decoded_cache_sets = 32U;
    static constexpr std::size_t decoded_cache_slots = decoded_cache_sets * 2U;
    std::deque<entry> dynamic_table_;
    std::vector<std::byte> huffman_scratch_;
    std::array<cached_block_entry, decoded_cache_slots> decoded_cache_{};
    std::uint32_t decoded_cache_lru_{0U};
    bool decoded_cache_any_{false};
    std::size_t dynamic_table_bytes_ = 0;
    std::size_t dynamic_table_limit_ = 4096;
};
} // namespace cnetmod::http::v2
