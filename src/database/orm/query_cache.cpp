module cnetmod.orm.query_cache;

namespace cnetmod::orm {
auto cache_key::params_equal(const param_value& a, const param_value& b)
    -> bool
{
    if (a.kind != b.kind)
        return false;
    switch (a.kind)
    {
    case param_value::kind_t::null_kind:
        return true;
    case param_value::kind_t::int64_kind:
        return a.int_val == b.int_val;
    case param_value::kind_t::uint64_kind:
        return a.uint_val == b.uint_val;
    case param_value::kind_t::double_kind:
        return a.double_val == b.double_val;
    case param_value::kind_t::string_kind:
    case param_value::kind_t::blob_kind:
        return a.str_val == b.str_val;
    case param_value::kind_t::date_kind:
        return a.date_val.year == b.date_val.year &&
            a.date_val.month == b.date_val.month &&
            a.date_val.day == b.date_val.day;
    case param_value::kind_t::datetime_kind:
        return a.datetime_val.year == b.datetime_val.year &&
            a.datetime_val.month == b.datetime_val.month &&
            a.datetime_val.day == b.datetime_val.day &&
            a.datetime_val.hour == b.datetime_val.hour &&
            a.datetime_val.minute == b.datetime_val.minute &&
            a.datetime_val.second == b.datetime_val.second;
    case param_value::kind_t::time_kind:
        return a.time_val.hours == b.time_val.hours &&
            a.time_val.minutes == b.time_val.minutes &&
            a.time_val.seconds == b.time_val.seconds;
    default:
        return false;
    }
}

auto cache_key::operator==(const cache_key& other) const -> bool
{
    if (statement_id != other.statement_id || sql != other.sql ||
        params.size() != other.params.size())
        return false;
    for (std::size_t i = 0; i < params.size(); ++i)
        if (!params_equal(params[i], other.params[i]))
            return false;
    return true;
}

auto cache_entry::is_expired(std::chrono::milliseconds ttl) const -> bool
{
    return std::chrono::steady_clock::now() - created_at > ttl;
}

query_cache::query_cache(cache_config config)
    : config_(std::move(config)) {}

auto query_cache::get(const cache_key& key) -> std::optional<result_set>
{
    concurrent_containers::exclusive_latch_guard lock{latch_};
    if (!config_.enabled)
        return std::nullopt;
    const auto it = cache_.find(key);
    if (it == cache_.end())
        return std::nullopt;
    auto& entry = it->second->second;
    if (entry.is_expired(config_.ttl))
    {
        lru_list_.erase(it->second);
        cache_.erase(it);
        return std::nullopt;
    }
    entry.last_accessed = std::chrono::steady_clock::now();
    ++entry.access_count;
    if (config_.use_lru)
        lru_list_.splice(lru_list_.begin(), lru_list_, it->second);
    return entry.data;
}

void query_cache::put(const cache_key& key, const result_set& data)
{
    concurrent_containers::exclusive_latch_guard lock{latch_};
    if (!config_.enabled || config_.max_size == 0U)
        return;
    const auto now = std::chrono::steady_clock::now();
    if (auto it = cache_.find(key); it != cache_.end())
    {
        auto& entry = it->second->second;
        entry.data = data;
        entry.created_at = now;
        entry.last_accessed = now;
        entry.access_count = 0;
        lru_list_.splice(lru_list_.begin(), lru_list_, it->second);
        return;
    }
    if (cache_.size() >= config_.max_size)
        evict_one();
    lru_list_.emplace_front(key, cache_entry{data, now, now, 0});
    cache_.emplace(lru_list_.front().first, lru_list_.begin());
}

void query_cache::clear()
{
    concurrent_containers::exclusive_latch_guard lock{latch_};
    cache_.clear();
    lru_list_.clear();
}

void query_cache::clear_statement(std::string_view statement_id)
{
    concurrent_containers::exclusive_latch_guard lock{latch_};
    for (auto it = cache_.begin(); it != cache_.end();)
    {
        if (it->first.statement_id == statement_id)
        {
            lru_list_.erase(it->second);
            it = cache_.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

auto query_cache::stats() const
    -> std::tuple<std::size_t, std::size_t, std::size_t>
{
    concurrent_containers::shared_latch_guard lock{latch_};
    std::size_t accesses{};
    for (const auto& [_, entry] : lru_list_)
        accesses += entry.access_count;
    return {cache_.size(), accesses, config_.max_size};
}

void query_cache::set_enabled(bool enabled)
{
    concurrent_containers::exclusive_latch_guard lock{latch_};
    config_.enabled = enabled;
}

auto query_cache::config() const noexcept -> const cache_config&
{
    return config_;
}

void query_cache::evict_one()
{
    if (lru_list_.empty())
        return;
    cache_.erase(lru_list_.back().first);
    lru_list_.pop_back();
}

second_level_cache::second_level_cache(cache_config config)
    : config_(std::move(config))
{
    if (config_.enabled)
        start_eviction_thread();
}

second_level_cache::~second_level_cache()
{
    stop_eviction_thread();
}

auto second_level_cache::get(const cache_key& key)
    -> std::optional<result_set>
{
    // Reads update LRU metadata, so this operation is a write transaction.
    // A single short CAS latch avoids a racy shared-to-exclusive upgrade.
    concurrent_containers::exclusive_latch_guard lock{latch_};
    if (!config_.enabled)
        return std::nullopt;
    const auto current = cache_.find(key);
    if (current == cache_.end())
        return std::nullopt;
    auto& entry = current->second->second;
    if (entry.is_expired(config_.ttl))
    {
        lru_list_.erase(current->second);
        cache_.erase(current);
        return std::nullopt;
    }
    entry.last_accessed = std::chrono::steady_clock::now();
    ++entry.access_count;
    if (config_.use_lru)
        lru_list_.splice(lru_list_.begin(), lru_list_, current->second);
    return entry.data;
}

void second_level_cache::put(const cache_key& key, const result_set& data)
{
    concurrent_containers::exclusive_latch_guard lock{latch_};
    if (!config_.enabled || config_.max_size == 0U)
        return;
    const auto now = std::chrono::steady_clock::now();
    if (auto it = cache_.find(key); it != cache_.end())
    {
        auto& entry = it->second->second;
        entry.data = data;
        entry.created_at = now;
        entry.last_accessed = now;
        entry.access_count = 0;
        lru_list_.splice(lru_list_.begin(), lru_list_, it->second);
        return;
    }
    if (cache_.size() >= config_.max_size)
        evict_one();
    lru_list_.emplace_front(key, cache_entry{data, now, now, 0});
    cache_.emplace(lru_list_.front().first, lru_list_.begin());
}

void second_level_cache::clear()
{
    concurrent_containers::exclusive_latch_guard lock{latch_};
    cache_.clear();
    lru_list_.clear();
}

void second_level_cache::clear_statement(std::string_view statement_id)
{
    concurrent_containers::exclusive_latch_guard lock{latch_};
    for (auto it = cache_.begin(); it != cache_.end();)
    {
        if (it->first.statement_id == statement_id)
        {
            lru_list_.erase(it->second);
            it = cache_.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

void second_level_cache::set_enabled(bool enabled)
{
    {
        concurrent_containers::exclusive_latch_guard lock{latch_};
        config_.enabled = enabled;
    }
    if (enabled && !eviction_thread_.joinable())
        start_eviction_thread();
    else if (!enabled && eviction_thread_.joinable())
        stop_eviction_thread();
}

void second_level_cache::evict_one()
{
    if (lru_list_.empty())
        return;
    cache_.erase(lru_list_.back().first);
    lru_list_.pop_back();
}

void second_level_cache::start_eviction_thread()
{
    {
        std::lock_guard guard{eviction_mutex_};
        stop_eviction_ = false;
    }
    eviction_thread_ = std::jthread([this](std::stop_token stop)
        {
            std::unique_lock guard{eviction_mutex_};
            while (!stop.stop_requested() && !stop_eviction_)
            {
                if (eviction_cv_.wait_for(guard, config_.eviction_interval,
                        [this, &stop]()
                        {
                            return stop.stop_requested() || stop_eviction_.load();
                        }))
                {
                    break;
                }
                guard.unlock();
                evict_expired();
                guard.lock();
            }
        });
}

void second_level_cache::stop_eviction_thread()
{
    {
        std::lock_guard guard{eviction_mutex_};
        stop_eviction_ = true;
    }
    eviction_cv_.notify_all();
    if (eviction_thread_.joinable())
    {
        eviction_thread_.request_stop();
        eviction_cv_.notify_all();
        eviction_thread_.join();
    }
}

void second_level_cache::evict_expired()
{
    concurrent_containers::exclusive_latch_guard lock{latch_};
    for (auto it = cache_.begin(); it != cache_.end();)
    {
        if (it->second->second.is_expired(config_.ttl))
        {
            lru_list_.erase(it->second);
            it = cache_.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

auto global_second_level_cache() -> second_level_cache&
{
    static second_level_cache instance;
    return instance;
}
} // namespace cnetmod::orm

auto std::hash<cnetmod::orm::cache_key>::operator()(
    const cnetmod::orm::cache_key& key) const noexcept -> std::size_t
{
    std::size_t hash = std::hash<std::string>{}(key.statement_id);
    hash ^= std::hash<std::string>{}(key.sql) + 0x9e3779b9 + (hash << 6) +
        (hash >> 2);
    for (const auto& param : key.params)
    {
        std::size_t value{};
        switch (param.kind)
        {
        case cnetmod::orm::param_value::kind_t::int64_kind:
            value = std::hash<std::int64_t>{}(param.int_val);
            break;
        case cnetmod::orm::param_value::kind_t::uint64_kind:
            value = std::hash<std::uint64_t>{}(param.uint_val);
            break;
        case cnetmod::orm::param_value::kind_t::double_kind:
            value = std::hash<double>{}(param.double_val);
            break;
        case cnetmod::orm::param_value::kind_t::string_kind:
        case cnetmod::orm::param_value::kind_t::blob_kind:
            value = std::hash<std::string>{}(param.str_val);
            break;
        default:
            break;
        }
        hash ^= value + 0x9e3779b9 + (hash << 6) + (hash >> 2);
    }
    return hash;
}
