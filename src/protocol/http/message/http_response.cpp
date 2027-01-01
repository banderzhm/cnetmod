module;

#include <cnetmod/config.hpp>

module cnetmod.protocol.http;

import std;
import :response;

namespace cnetmod::http {

namespace {
    auto header_equal(std::string_view left, std::string_view right) noexcept
        -> bool
    {
        if (left.size() != right.size())
            return false;
        // Names are almost always written in their canonical case.
        if (std::memcmp(left.data(), right.data(), left.size()) == 0)
            return true;
        for (std::size_t index{}; index < left.size(); ++index)
        {
            const auto a = static_cast<unsigned char>(left[index]);
            const auto b = static_cast<unsigned char>(right[index]);
            if (a == b)
                continue;
            const auto la = static_cast<unsigned char>(
                a | (static_cast<unsigned char>(static_cast<unsigned>(a - 'A') < 26U) << 5U));
            const auto lb = static_cast<unsigned char>(
                b | (static_cast<unsigned char>(static_cast<unsigned>(b - 'A') < 26U) << 5U));
            if (la != lb)
                return false;
        }
        return true;
    }
} // namespace

prepared_response::prepared_response(int status_code, std::string content_type,
    std::string body)
    : status_code_(status_code),
      content_type_(std::move(content_type)),
      body_(std::make_shared<const std::string>(std::move(body)))
{
    content_length_ = std::to_string(body_->size());
    response encoded{status_code_};
    encoded.set_header("Content-Type", content_type_);
    encoded.set_shared_body(body_);
    encoded_h1_ =
        std::make_shared<const std::string>(encoded.serialize());
}

auto prepared_response::status_code() const noexcept -> int
{
    return status_code_;
}

auto prepared_response::content_type() const noexcept -> std::string_view
{
    return content_type_;
}

auto prepared_response::body() const noexcept
    -> const std::shared_ptr<const std::string>&
{
    return body_;
}

response::response() = default;

response::response(int status_code, http_version version)
    : status_code_(status_code), version_(version) {}

auto response::set_status(int code) noexcept -> response&
{
    invalidate_prepared_h1();
    borrowed_h1_headers_ = {};
    status_code_ = code;
    return *this;
}

auto response::set_status_message(std::string_view msg) -> response&
{
    invalidate_prepared_h1();
    borrowed_h1_headers_ = {};
    status_msg_ = std::string(msg);
    has_extended_state_ = true;
    return *this;
}

auto response::set_version(http_version version) noexcept -> response&
{
    invalidate_prepared_h1();
    borrowed_h1_headers_ = {};
    version_ = version;
    return *this;
}

auto response::set_header(std::string_view key, std::string_view value)
    -> response&
{
    invalidate_prepared_h1();
    if (!repeated_headers_.empty())
    {
        std::erase_if(repeated_headers_, [key](const auto& entry)
            { return header_equal(entry.first, key); });
    }
    if (const auto slot = common_header_slot(key))
        return set_common_header(*slot, value);
    if (header_equal(key, "Date"))
        has_cached_date_header_ = false;
    headers_[std::string(key)] = std::string(value);
    has_extended_state_ = true;
    invalidate_headers_snapshot();
    return *this;
}

auto response::set_header_owned(std::string_view key, std::string value)
    -> response&
{
    invalidate_prepared_h1();
    if (!repeated_headers_.empty())
    {
        std::erase_if(repeated_headers_, [key](const auto& entry)
            { return header_equal(entry.first, key); });
    }
    if (const auto slot = common_header_slot(key))
        return set_common_header_owned(*slot, std::move(value));
    if (header_equal(key, "Date"))
        has_cached_date_header_ = false;
    headers_[std::string(key)] = std::move(value);
    has_extended_state_ = true;
    invalidate_headers_snapshot();
    return *this;
}

auto response::set_content_type(std::string_view value) -> response&
{
    invalidate_prepared_h1();
    return set_common_header(1U, value);
}

auto response::append_header(std::string_view key, std::string_view value)
    -> response&
{
    invalidate_prepared_h1();
    if (const auto slot = common_header_slot(key))
    {
        auto& header = common_headers_[*slot];
        if (common_header_present(*slot))
        {
            header += ", ";
            header += value;
        }
        else
        {
            header.assign(value);
            active_common_headers_ |= static_cast<std::uint16_t>(1U << *slot);
        }
        if (*slot == 6)
            has_cached_date_header_ = false;
        invalidate_headers_snapshot();
        return *this;
    }
    has_extended_state_ = true;
    if (header_equal(key, "Date") && has_cached_date_header_)
    {
        headers_["Date"] = std::string{cached_date_header_.data(),
            cached_date_header_.size()};
        has_cached_date_header_ = false;
    }
    auto it = headers_.find(key);
    if (it != headers_.end())
    {
        // RFC 9110 §5.3: Set-Cookie MUST NOT be folded with ", " because
        // Expires dates themselves contain commas. Preserve each occurrence
        // independently in repeated_headers_.
        if (header_equal(key, "Set-Cookie"))
        {
            if (std::ranges::none_of(repeated_headers_, [key](const auto& entry)
                    { return header_equal(entry.first, key); }))
            {
                repeated_headers_.emplace_back(it->first, it->second);
            }
            repeated_headers_.emplace_back(std::string(key), std::string(value));
        }
        else
        {
            if (std::ranges::none_of(repeated_headers_, [key](const auto& entry)
                    { return header_equal(entry.first, key); }))
            {
                repeated_headers_.emplace_back(it->first, it->second);
            }
            repeated_headers_.emplace_back(std::string(key), std::string(value));
            it->second += ", ";
            it->second += value;
        }
    }
    else
    {
        headers_[std::string(key)] = std::string(value);
    }
    invalidate_headers_snapshot();
    return *this;
}

auto response::set_trailer(std::string_view key, std::string_view value)
    -> response&
{
    invalidate_prepared_h1();
    trailers_[std::string(key)] = std::string(value);
    has_extended_state_ = true;
    return *this;
}

auto response::append_trailer(std::string_view key, std::string_view value)
    -> response&
{
    invalidate_prepared_h1();
    has_extended_state_ = true;
    auto it = trailers_.find(std::string(key));
    if (it != trailers_.end())
    {
        it->second += ", ";
        it->second += value;
    }
    else
    {
        trailers_[std::string(key)] = std::string(value);
    }
    return *this;
}

auto response::remove_header(std::string_view key) -> response&
{
    invalidate_prepared_h1();
    if (!repeated_headers_.empty())
    {
        std::erase_if(repeated_headers_, [key](const auto& entry)
            { return header_equal(entry.first, key); });
    }
    if (const auto slot = common_header_slot(key))
    {
        common_headers_[*slot].clear();
        active_common_headers_ &=
            static_cast<std::uint16_t>(~(1U << *slot));
        if (*slot == 6)
            has_cached_date_header_ = false;
        invalidate_headers_snapshot();
        return *this;
    }
    if (header_equal(key, "Date"))
        has_cached_date_header_ = false;
    headers_.erase(key);
    invalidate_headers_snapshot();
    return *this;
}

auto response::set_body(std::string_view body) -> response&
{
    if (has_extended_state_) [[unlikely]]
    {
        invalidate_prepared_h1();
        restore_generation_buffer();
        shared_body_.reset();
        borrowed_body_ = {};
        borrowed_lease_.reset();
        borrowed_preencoded_h2_headers_ = nullptr;
        body_source_.reset();
    }
    body_.assign(body);
    refresh_content_length();
    return *this;
}

void response::refresh_content_length()
{
    const auto sz = body_.size();
    if (sz < 10U)
    {
        const char ch = static_cast<char>('0' + sz);
        set_common_header(0, std::string_view{&ch, 1U});
        return;
    }
    if (sz < 100U)
    {
        const char pair[2]{
            static_cast<char>('0' + (sz / 10U)),
            static_cast<char>('0' + (sz % 10U))};
        set_common_header(0, std::string_view{pair, 2U});
        return;
    }
    std::array<char, 24> length{};
    const auto [end, error] = std::to_chars(
        length.data(), length.data() + length.size(), sz);
    if (error == std::errc{})
        set_common_header(0, {length.data(), end});
}

auto response::set_body(std::string body) -> response&
{
    if (has_extended_state_) [[unlikely]]
    {
        invalidate_prepared_h1();
        restore_generation_buffer();
        shared_body_.reset();
        borrowed_body_ = {};
        borrowed_lease_.reset();
        borrowed_preencoded_h2_headers_ = nullptr;
        body_source_.reset();
    }
    body_ = std::move(body);
    refresh_content_length();
    return *this;
}

auto response::set_shared_body(std::shared_ptr<const std::string> body)
    -> response&
{
    invalidate_prepared_h1();
    restore_generation_buffer();
    body_.clear();
    borrowed_body_ = {};
    borrowed_lease_.reset();
    borrowed_preencoded_h2_headers_ = nullptr;
    body_source_.reset();
    shared_body_ = std::move(body);
    has_extended_state_ = true;
    std::array<char, 24> length{};
    const auto size = shared_body_ ? shared_body_->size() : 0U;
    const auto [end, error] = std::to_chars(
        length.data(), length.data() + length.size(), size);
    if (error == std::errc{})
        set_common_header(0, {length.data(), end});
    return *this;
}

auto response::set_shared_body_preserve_headers(
    std::shared_ptr<const std::string> body) -> response&
{
    invalidate_prepared_h1();
    restore_generation_buffer();
    body_.clear();
    borrowed_body_ = {};
    borrowed_lease_.reset();
    borrowed_preencoded_h2_headers_ = nullptr;
    body_source_.reset();
    shared_body_ = std::move(body);
    has_extended_state_ = true;
    return *this;
}

auto response::set_borrowed_body(std::string_view body, borrowed_lease lease)
    -> response&
{
    invalidate_prepared_h1();
    restore_generation_buffer();
    body_.clear();
    shared_body_.reset();
    body_source_.reset();
    borrowed_body_ = body;
    borrowed_lease_ = std::move(lease);
    has_extended_state_ = true;
    std::array<char, 24> length{};
    const auto [end, error] = std::to_chars(
        length.data(), length.data() + length.size(), borrowed_body_.size());
    if (error == std::errc{})
        set_common_header(0, {length.data(), end});
    return *this;
}

auto response::set_borrowed_body_preserve_headers(
    std::string_view body, borrowed_lease lease) -> response&
{
    invalidate_prepared_h1();
    restore_generation_buffer();
    body_.clear();
    shared_body_.reset();
    body_source_.reset();
    borrowed_body_ = body;
    borrowed_lease_ = std::move(lease);
    has_extended_state_ = true;
    return *this;
}

auto response::set_borrowed_h1_headers(std::string_view headers) noexcept
    -> response&
{
    prepared_h1_valid_ = false;
    borrowed_h1_headers_ = headers;
    has_extended_state_ = true;
    return *this;
}

auto response::set_borrowed_preencoded_h2_headers(
    const preencoded_header_block* block) noexcept -> response&
{
    borrowed_preencoded_h2_headers_ = block;
    has_extended_state_ = true;
    return *this;
}

auto response::set_body_preserve_headers(std::string body) -> response&
{
    invalidate_prepared_h1();
    restore_generation_buffer();
    shared_body_.reset();
    borrowed_body_ = {};
    borrowed_lease_.reset();
    borrowed_preencoded_h2_headers_ = nullptr;
    body_source_.reset();
    body_ = std::move(body);
    return *this;
}

auto response::set_body_source(std::shared_ptr<response_body_source> source)
    -> response&
{
    invalidate_prepared_h1();
    restore_generation_buffer();
    body_.clear();
    shared_body_.reset();
    borrowed_body_ = {};
    borrowed_lease_.reset();
    borrowed_preencoded_h2_headers_ = nullptr;
    body_source_ = std::move(source);
    has_extended_state_ = true;
    remove_header("Content-Length");
    if (body_source_ && body_source_->content_length())
        set_header("Content-Length",
            std::to_string(*body_source_->content_length()));
    return *this;
}

auto response::set_prepared(const prepared_response& value) -> response&
{
    const auto can_reuse_h1 = version_ == http_version::http_1_1 &&
        header_count() == 0U;
    invalidate_prepared_h1();
    restore_generation_buffer();
    status_code_ = value.status_code_;
    body_.clear();
    borrowed_body_ = {};
    borrowed_lease_.reset();
    borrowed_preencoded_h2_headers_ = nullptr;
    body_source_.reset();
    shared_body_ = value.body_;
    has_extended_state_ = true;
    set_common_header(0U, value.content_length_);
    set_common_header(1U, value.content_type_);
    if (can_reuse_h1)
    {
        if (prepared_h1_ != value.encoded_h1_)
            prepared_h1_ = value.encoded_h1_;
        prepared_h1_valid_ = true;
    }
    return *this;
}

void response::reset(int status_code, http_version version) noexcept
{
    status_code_ = status_code;
    version_ = version;
    if (auto active = active_common_headers_; active != 0U)
    {
        active_common_headers_ = 0U;
        do
        {
            const auto slot = static_cast<std::size_t>(std::countr_zero(active));
            common_headers_[slot].clear();
            active &= static_cast<std::uint16_t>(active - 1U);
        } while (active != 0U);
    }
    if (!body_.empty())
        body_.clear();
    omit_h2_content_length_ = false;
    response_delay_ns_ = 0U;
    if (has_extended_state_ || headers_snapshot_valid_ || body_is_transformed_) [[unlikely]]
        reset_extended();
}

void response::reset_extended() noexcept
{
    if (prepared_h1_valid_ || prepared_h1_)
        invalidate_prepared_h1();
    if (body_is_transformed_)
        restore_generation_buffer();
    if (!status_msg_.empty())
        status_msg_.clear();
    if (!headers_.empty())
        headers_.clear();
    if (!repeated_headers_.empty())
        repeated_headers_.clear();
    if (headers_snapshot_valid_ || !headers_snapshot_.empty())
        invalidate_headers_snapshot();
    if (!trailers_.empty())
        trailers_.clear();
    if (shared_body_)
        shared_body_.reset();
    borrowed_body_ = {};
    if (borrowed_lease_)
        borrowed_lease_.reset();
    borrowed_h1_headers_ = {};
    borrowed_preencoded_h2_headers_ = nullptr;
    direct_body_writer_ = nullptr;
    direct_body_max_bytes_ = 0U;
    if (body_source_)
        body_source_.reset();
    if (preencoded_h2_headers_)
        preencoded_h2_headers_.reset();
    has_cached_date_header_ = false;
    has_extended_state_ = false;
}

void response::restore_generation_buffer() noexcept
{
    if (body_is_transformed_)
    {
        body_.swap(transformed_body_);
        body_is_transformed_ = false;
    }
    transformed_body_.clear();
}

auto response::set_cookie(std::string_view name, std::string_view value,
    std::string_view domain, std::string_view path,
    std::optional<std::chrono::seconds> max_age,
    bool secure, bool http_only) -> response&
{
    cookie c;
    c.name = std::string(name);
    c.value = std::string(value);
    if (!domain.empty())
        c.domain = std::string(domain);
    c.path = std::string(path);
    c.max_age = max_age;
    c.secure = secure;
    c.http_only = http_only;
    return append_header("Set-Cookie", c.to_set_cookie_header());
}

auto response::set_cookie(const cookie& c) -> response&
{
    return append_header("Set-Cookie", c.to_set_cookie_header());
}

auto response::status_code() const noexcept -> int
{
    return status_code_;
}

auto response::version() const noexcept -> http_version
{
    return version_;
}

auto response::headers() const -> const header_map&
{
    materialize_headers();
    return headers_snapshot_;
}

auto response::get_headers(std::string_view key) const
    -> std::vector<std::string_view>
{
    std::vector<std::string_view> out;
    bool found_repeated = false;
    for (const auto& [name, value] : repeated_headers_)
    {
        if (header_equal(name, key))
        {
            out.emplace_back(value);
            found_repeated = true;
        }
    }
    if (found_repeated)
        return out;
    const auto single = get_header(key);
    if (!single.empty())
        out.emplace_back(single);
    return out;
}

auto response::header_fields() const
    -> std::vector<std::pair<std::string, std::string>>
{
    std::vector<std::pair<std::string, std::string>> out;
    const auto& all = headers();
    out.reserve(all.size() + repeated_headers_.size());
    for (const auto& [name, value] : all)
    {
        bool expanded = false;
        for (const auto& [rname, rvalue] : repeated_headers_)
        {
            if (header_equal(rname, name))
            {
                out.emplace_back(rname, rvalue);
                expanded = true;
            }
        }
        if (!expanded)
            out.emplace_back(name, value);
    }
    return out;
}

auto response::trailers() const noexcept -> const header_map&
{
    return trailers_;
}

auto response::body() const noexcept -> std::string_view
{
    if (!borrowed_body_.empty() || borrowed_lease_)
        return borrowed_body_;
    return shared_body_ ? std::string_view{*shared_body_}
                        : std::string_view{body_};
}

auto response::take_headers() -> header_map
{
    invalidate_prepared_h1();
    materialize_headers();
    headers_snapshot_valid_ = false;
    return std::move(headers_snapshot_);
}

auto response::header_count() const noexcept -> std::size_t
{
    return headers_.size() + (has_cached_date_header_ ? 1U : 0U) +
        static_cast<std::size_t>(std::popcount(active_common_headers_));
}

auto response::take_trailers() noexcept -> header_map
{
    invalidate_prepared_h1();
    return std::move(trailers_);
}

auto response::take_body() noexcept -> std::string
{
    invalidate_prepared_h1();
    return std::move(body_);
}

auto response::shared_body() const noexcept
    -> const std::shared_ptr<const std::string>&
{
    return shared_body_;
}

auto response::take_shared_body() noexcept
    -> std::shared_ptr<const std::string>
{
    invalidate_prepared_h1();
    return std::exchange(shared_body_, {});
}

auto response::body_source() const noexcept
    -> const std::shared_ptr<response_body_source>&
{
    return body_source_;
}

auto response::take_body_source() noexcept
    -> std::shared_ptr<response_body_source>
{
    invalidate_prepared_h1();
    return std::exchange(body_source_, {});
}

auto response::set_preencoded_h2_headers(
    std::shared_ptr<const preencoded_header_block> block) -> response&
{
    preencoded_h2_headers_ = std::move(block);
    has_extended_state_ = true;
    return *this;
}

auto response::preencoded_h2_headers() const noexcept
    -> const std::shared_ptr<const preencoded_header_block>&
{
    return preencoded_h2_headers_;
}

auto response::take_preencoded_h2_headers() noexcept
    -> std::shared_ptr<const preencoded_header_block>
{
    return std::exchange(preencoded_h2_headers_, {});
}

auto response::borrowed_body() const noexcept -> std::string_view
{
    return borrowed_body_;
}

auto response::has_borrowed_lease() const noexcept -> bool
{
    return static_cast<bool>(borrowed_lease_);
}

auto response::take_borrowed_lease() noexcept -> borrowed_lease
{
    return std::exchange(borrowed_lease_, {});
}

auto response::borrowed_preencoded_h2_headers() const noexcept
    -> const preencoded_header_block*
{
    return borrowed_preencoded_h2_headers_;
}

auto response::take_borrowed_preencoded_h2_headers() noexcept
    -> const preencoded_header_block*
{
    return std::exchange(borrowed_preencoded_h2_headers_, nullptr);
}

auto response::get_header(std::string_view key) const -> std::string_view
{
    if (const auto slot = common_header_slot(key))
    {
        if (common_header_present(*slot))
            return common_headers_[*slot];
        if (*slot == 6 && has_cached_date_header_)
            return {cached_date_header_.data(), cached_date_header_.size()};
    }
    if (header_equal(key, "Date") && has_cached_date_header_)
        return {cached_date_header_.data(), cached_date_header_.size()};
    auto it = headers_.find(key);
    if (it != headers_.end())
        return std::string_view(it->second);
    if (!borrowed_h1_headers_.empty())
    {
        std::size_t pos = borrowed_h1_headers_.find("\r\n");
        while (pos != std::string_view::npos && pos + 2U < borrowed_h1_headers_.size())
        {
            const std::size_t line_start = pos + 2U;
            const std::size_t line_end = borrowed_h1_headers_.find("\r\n", line_start);
            const auto line = line_end == std::string_view::npos
                ? borrowed_h1_headers_.substr(line_start)
                : borrowed_h1_headers_.substr(line_start, line_end - line_start);
            const auto colon = line.find(':');
            if (colon != std::string_view::npos &&
                header_equal(line.substr(0, colon), key))
            {
                auto val = line.substr(colon + 1U);
                while (!val.empty() && (val.front() == ' ' || val.front() == '\t'))
                    val.remove_prefix(1U);
                return val;
            }
            pos = line_end;
        }
    }
    return {};
}

auto response::has_content_length() const noexcept -> bool
{
    return (active_common_headers_ & (1U << 0U)) != 0U ||
        !borrowed_h1_headers_.empty();
}

auto response::is_streamed() const noexcept -> bool
{
    return common_header_present(5U) && common_headers_[5U] == "1";
}

auto response::serialize(header_order order) const -> std::string
{
    std::string out;
    append_serialized_headers_to(out, body().size(), order);
    out += body();
    return out;
}

void response::set_cached_date_header(std::array<char, 29U> value) noexcept
{
    prepared_h1_valid_ = false;
    cached_date_header_ = value;
    has_cached_date_header_ = true;
    has_extended_state_ = true;
    common_headers_[6].clear();
    active_common_headers_ &= static_cast<std::uint16_t>(~(1U << 6U));
    invalidate_headers_snapshot();
}

auto response::cached_date_header() const noexcept -> std::string_view
{
    return has_cached_date_header_
        ? std::string_view{cached_date_header_.data(), cached_date_header_.size()}
        : std::string_view{};
}

void response::serialize_to(std::string& output) const
{
    output.clear();
    append_serialized_to(output);
}

void response::append_serialized_to(std::string& output) const
{
    if (prepared_h1_valid_ && prepared_h1_)
    {
        output += *prepared_h1_;
        return;
    }
    const auto body_view = body();
    append_serialized_headers_to(output, body_view.size());
    output += body_view;
}

void response::append_serialized_headers_to(std::string& output,
    std::size_t reserve_extra, header_order order) const
{
    if (order == header_order::storage &&
        version_ == http_version::http_1_1 &&
        status_code_ == 200 &&
        status_msg_.empty() &&
        borrowed_h1_headers_.empty() &&
        !has_cached_date_header_ &&
        headers_.empty() &&
        repeated_headers_.empty() &&
        active_common_headers_ == 0x3U) [[likely]]
    {
        const auto& cl = common_headers_[0];
        const auto& ct = common_headers_[1];
        constexpr std::string_view k_p0 = "HTTP/1.1 200 OK\r\nContent-Length: ";
        constexpr std::string_view k_p1 = "\r\nContent-Type: ";
        constexpr std::string_view k_p2 = "\r\n\r\n";
        const std::size_t hdr_len = k_p0.size() + cl.size() + k_p1.size() + ct.size() + k_p2.size();
        const std::size_t old_len = output.size();
        if (output.capacity() < old_len + hdr_len + reserve_extra) [[unlikely]]
            output.reserve(old_len + hdr_len + reserve_extra);
        output.resize_and_overwrite(old_len + hdr_len,
            [&](char* dst, std::size_t) noexcept -> std::size_t
            {
                char* w = dst + old_len;
                std::memcpy(w, k_p0.data(), k_p0.size());
                w += k_p0.size();
                std::memcpy(w, cl.data(), cl.size());
                w += cl.size();
                std::memcpy(w, k_p1.data(), k_p1.size());
                w += k_p1.size();
                std::memcpy(w, ct.data(), ct.size());
                w += ct.size();
                std::memcpy(w, k_p2.data(), k_p2.size());
                return old_len + hdr_len;
            });
        return;
    }
    const auto append_field = [&](std::string_view name, std::string_view value)
    {
        const auto emit = [&](std::string_view field_value)
        {
            output.append(name);
            output.append(": ", 2U);
            output.append(field_value);
            output.append("\r\n", 2U);
        };
        if (!repeated_headers_.empty() && header_equal(name, "Set-Cookie"))
        {
            bool found = false;
            for (const auto& [key, item] : repeated_headers_)
            {
                if (!header_equal(key, name))
                    continue;
                emit(item);
                found = true;
            }
            if (found)
                return;
        }
        emit(value);
    };
    if (!borrowed_h1_headers_.empty() && order == header_order::storage &&
        version_ == http_version::http_1_1 && status_code_ == 200 &&
        status_msg_.empty())
    {
        std::size_t extra_size =
            (has_cached_date_header_ ? (8U + cached_date_header_.size()) : 0U) + 2U;
        auto active = active_common_headers_;
        while (active != 0)
        {
            const auto slot = static_cast<std::size_t>(std::countr_zero(active));
            extra_size += common_header_name(slot).size() +
                common_headers_[slot].size() + 4U;
            active &= static_cast<std::uint16_t>(active - 1U);
        }
        for (const auto& [name, value] : headers_)
            extra_size += name.size() + value.size() + 4U;
        output.reserve(output.size() + borrowed_h1_headers_.size() +
            extra_size + reserve_extra);
        output.append(borrowed_h1_headers_);
        if (has_cached_date_header_)
        {
            output.append("Date: ", 6U);
            output.append(cached_date_header_.data(), cached_date_header_.size());
            output.append("\r\n", 2U);
        }
        active = active_common_headers_;
        while (active != 0)
        {
            const auto slot = static_cast<std::size_t>(std::countr_zero(active));
            output.append(common_header_name(slot));
            output.append(": ", 2U);
            output.append(common_headers_[slot]);
            output.append("\r\n", 2U);
            active &= static_cast<std::uint16_t>(active - 1U);
        }
        for (const auto& [name, value] : headers_)
        {
            append_field(name, value);
        }
        output.append("\r\n", 2U);
        return;
    }
    const auto reserve_size = 64U + reserve_extra +
        (has_cached_date_header_ ? cached_date_header_.size() + 8U : 0U) +
        std::accumulate(headers_.begin(), headers_.end(), std::size_t{},
            [](std::size_t total, const auto& header)
            {
                return total + header.first.size() + header.second.size() + 4U;
            });
    std::size_t common_size{};
    auto active = active_common_headers_;
    while (active != 0)
    {
        const auto slot = static_cast<std::size_t>(std::countr_zero(active));
        common_size += common_header_name(slot).size() +
            common_headers_[slot].size() + 4U;
        active &= static_cast<std::uint16_t>(active - 1U);
    }
    output.reserve(output.size() + reserve_size + common_size);
    // Merge the fixed header cache with the sorted extension headers. Storage
    // slots remain the default fast path; callers with a stable wire contract
    // can request name ordering without allocating a compatibility snapshot.
    const auto visit_ordered_headers = [&](auto&& visit)
    {
        if (order == header_order::storage)
        {
            if (has_cached_date_header_)
                visit("Date", std::string_view{cached_date_header_.data(), cached_date_header_.size()});
            auto remaining = active_common_headers_;
            while (remaining != 0)
            {
                const auto slot = static_cast<std::size_t>(std::countr_zero(remaining));
                visit(common_header_name(slot), common_headers_[slot]);
                remaining &= static_cast<std::uint16_t>(remaining - 1U);
            }
            for (const auto& [name, value] : headers_)
                visit(name, value);
            return;
        }
        constexpr std::array<std::size_t, common_header_count> ordered_slots{
            8, 2, 10, 0, 1, 6, 7, 9, 4, 3, 11, 5};
        const case_insensitive_less less;
        auto extension = headers_.begin();
        for (const auto slot : ordered_slots)
        {
            const auto cached_date = slot == 6 && has_cached_date_header_;
            if (!common_header_present(slot) && !cached_date)
                continue;
            const auto name = common_header_name(slot);
            while (extension != headers_.end() && less(extension->first, name))
            {
                visit(extension->first, extension->second);
                ++extension;
            }
            visit(name, cached_date
                ? std::string_view{cached_date_header_.data(), cached_date_header_.size()}
                : std::string_view{common_headers_[slot]});
        }
        for (; extension != headers_.end(); ++extension)
            visit(extension->first, extension->second);
    };
    if (repeated_headers_.empty() && version_ == http_version::http_1_1 &&
        status_msg_.empty() && status_code_ == 200)
    {
        // Hot path: the status line and every header are copied straight
        // into storage sized exactly once, with no per-piece append calls.
        constexpr std::string_view status_line{"HTTP/1.1 200 OK\r\n"};
        std::size_t total = status_line.size() + 2U + common_size;
        if (has_cached_date_header_)
            total += 6U + cached_date_header_.size() + 2U;
        for (const auto& [key, value] : headers_)
            total += key.size() + value.size() + 4U;
        const auto start = output.size();
        output.resize_and_overwrite(start + total,
            [&](char* buffer, std::size_t) noexcept
            {
                char* cursor = buffer + start;
                const auto put = [&cursor](std::string_view text) noexcept
                {
                    std::memcpy(cursor, text.data(), text.size());
                    cursor += text.size();
                };
                put(status_line);
                visit_ordered_headers([&](std::string_view name, std::string_view value)
                {
                    put(name);
                    put(": ");
                    put(value);
                    put("\r\n");
                });
                put("\r\n");
                return start + total;
            });
        return;
    }
    if (version_ == http_version::http_1_1 && status_msg_.empty())
    {
        switch (status_code_)
        {
        case 200:
            output += "HTTP/1.1 200 OK\r\n";
            break;
        case 201:
            output += "HTTP/1.1 201 Created\r\n";
            break;
        case 204:
            output += "HTTP/1.1 204 No Content\r\n";
            break;
        case 400:
            output += "HTTP/1.1 400 Bad Request\r\n";
            break;
        case 401:
            output += "HTTP/1.1 401 Unauthorized\r\n";
            break;
        case 403:
            output += "HTTP/1.1 403 Forbidden\r\n";
            break;
        case 404:
            output += "HTTP/1.1 404 Not Found\r\n";
            break;
        case 405:
            output += "HTTP/1.1 405 Method Not Allowed\r\n";
            break;
        case 429:
            output += "HTTP/1.1 429 Too Many Requests\r\n";
            break;
        case 500:
            output += "HTTP/1.1 500 Internal Server Error\r\n";
            break;
        case 503:
            output += "HTTP/1.1 503 Service Unavailable\r\n";
            break;
        default:
            output += "HTTP/1.1 ";
            output += std::to_string(status_code_);
            output += ' ';
            output += status_reason(status_code_);
            output += "\r\n";
            break;
        }
    }
    else
    {
        output += version_to_string(version_);
        output += ' ';
        output += std::to_string(status_code_);
        output += ' ';
        output += status_msg_.empty() ? status_reason(status_code_)
                                      : status_msg_;
        output += "\r\n";
    }
    visit_ordered_headers(append_field);
    output += "\r\n";
}

auto response::common_header_slot(std::string_view key) noexcept
    -> std::optional<std::size_t>
{
    switch (key.size())
    {
    case 4:
        if (header_equal(key, "Date"))
            return std::optional<std::size_t>{6};
        if (header_equal(key, "Vary"))
            return std::optional<std::size_t>{11};
        return std::nullopt;
    case 5:
        return header_equal(key, "Allow") ? std::optional<std::size_t>{8}
                                          : std::nullopt;
    case 6:
        return header_equal(key, "Server") ? std::optional<std::size_t>{4}
                                           : std::nullopt;
    case 8:
        return header_equal(key, "Location") ? std::optional<std::size_t>{7}
                                             : std::nullopt;
    case 10:
        if (header_equal(key, "Connection"))
            return 2;
        if (header_equal(key, "X-Streamed"))
            return 5;
        return std::nullopt;
    case 11:
        return header_equal(key, "Retry-After")
            ? std::optional<std::size_t>{9}
            : std::nullopt;
    case 12:
        return header_equal(key, "Content-Type")
            ? std::optional<std::size_t>{1}
            : std::nullopt;
    case 14:
        return header_equal(key, "Content-Length")
            ? std::optional<std::size_t>{0}
            : std::nullopt;
    case 16:
        return header_equal(key, "Content-Encoding")
            ? std::optional<std::size_t>{10}
            : std::nullopt;
    case 17:
        return header_equal(key, "Transfer-Encoding")
            ? std::optional<std::size_t>{3}
            : std::nullopt;
    default:
        break;
    }
    return std::nullopt;
}

auto response::common_header_name(std::size_t slot) noexcept
    -> std::string_view
{
    constexpr std::array<std::string_view, common_header_count> names{
        "Content-Length", "Content-Type", "Connection", "Transfer-Encoding",
        "Server", "X-Streamed", "Date", "Location", "Allow", "Retry-After",
        "Content-Encoding", "Vary"};
    return names[slot];
}

void response::invalidate_headers_snapshot() noexcept
{
    headers_snapshot_valid_ = false;
}

void response::invalidate_prepared_h1() noexcept
{
    prepared_h1_valid_ = false;
}

void response::materialize_headers() const
{
    if (headers_snapshot_valid_)
        return;
    headers_snapshot_ = headers_;
    if (has_cached_date_header_)
        headers_snapshot_["Date"] = std::string{
            cached_date_header_.data(), cached_date_header_.size()};
    auto active = active_common_headers_;
    while (active != 0)
    {
        const auto slot = static_cast<std::size_t>(std::countr_zero(active));
        headers_snapshot_[std::string{common_header_name(slot)}] =
            common_headers_[slot];
        active &= static_cast<std::uint16_t>(active - 1U);
    }
    headers_snapshot_valid_ = true;
}

auto response::set_common_header(std::size_t slot, std::string_view value)
    -> response&
{
    common_headers_[slot].assign(value);
    active_common_headers_ |= static_cast<std::uint16_t>(1U << slot);
    if (slot == 6)
        has_cached_date_header_ = false;
    invalidate_headers_snapshot();
    return *this;
}

auto response::set_common_header_owned(std::size_t slot, std::string value)
    -> response&
{
    common_headers_[slot] = std::move(value);
    active_common_headers_ |= static_cast<std::uint16_t>(1U << slot);
    if (slot == 6)
        has_cached_date_header_ = false;
    invalidate_headers_snapshot();
    return *this;
}

} // namespace cnetmod::http
