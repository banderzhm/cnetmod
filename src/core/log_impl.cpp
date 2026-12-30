module;

#include <cstdio>

#ifdef _WIN32
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <windows.h>
#endif

module cnetmod.core.log;
import std;
import cnetmod.utils.concurrent_containers.atomic_rw_latch;
import cnetmod.utils.concurrent_containers.queue;

namespace logger {
namespace concurrent_containers = cnetmod::concurrent_containers;
}

namespace logger::detail {

struct log_event
{
    level severity{};
    output_format format{output_format::text};
    bool has_source{};
    std::uint32_t source_line{};
    const char* source_file{nullptr};
    std::size_t thread_hash{};
    std::chrono::system_clock::time_point observed_at;
    std::string message;
    std::string trace_id;
    std::string span_id;
};

struct logger_state
{
    // Configuration and sink lifetime need short synchronous transactions;
    // the hot producer/consumer path itself is lock-free atomic + CAS MPMC.
    concurrent_containers::atomic_rw_latch config_latch;
    concurrent_containers::atomic_rw_latch lifecycle_latch;
    concurrent_containers::bounded_mpmc_queue<log_event> queue{65536};
    std::jthread worker;
    std::ofstream file;
    std::string name{"cnetmod"};
    std::atomic<std::size_t> queue_limit{65536};
    std::atomic<std::size_t> queued{};
    std::atomic<std::size_t> active_writes{};
    std::atomic<std::uint64_t> dropped{};
    std::atomic<std::uint64_t> work_epoch{};
    std::atomic<std::uint64_t> drain_epoch{};
    std::atomic<level> threshold{level::info};
    std::atomic<output_format> format{output_format::text};
    std::atomic<bool> worker_running{false};
    std::atomic<bool> has_observers{false};
    bool console{true};
    std::atomic_bool stopping{};
    bool ansi{};
    std::vector<std::pair<observer_id, observer>> observers;
    observer_id next_observer_id{1};
};

auto state() -> logger_state&
{
    static logger_state instance;
    return instance;
}

// Keep names in level order so emission can use a direct lookup.
constexpr auto level_names = std::to_array<std::string_view>({
    "trace", "debug", "info", "warn", "error", "critical", "off"});
static_assert(level_names.size() == static_cast<std::size_t>(level::off) + 1);

auto level_name(level value) -> std::string_view
{
    const auto index = static_cast<std::size_t>(value);
    if (index < level_names.size())
        return level_names[index];
    return "unknown";
}

auto current_thread_hash() noexcept -> std::size_t
{
    thread_local const auto cached =
        std::hash<std::thread::id>{}(std::this_thread::get_id());
    return cached;
}

auto filename(std::string_view path) noexcept -> std::string_view
{
    const auto pos = path.find_last_of("/\\");
    return pos == std::string_view::npos ? path : path.substr(pos + 1);
}

struct worker_formatter
{
    std::chrono::sys_seconds cached_sec{};
    bool has_cached_sec{false};
    char sec_prefix[20]{}; // "YYYY-MM-DD HH:MM:SS."
    char ts_buf[32]{};
    char tid_buf[32]{};
    std::string source_buf;
    std::string line_buf;

    worker_formatter()
    {
        source_buf.reserve(64);
        line_buf.reserve(512);
    }

    auto format_timestamp(std::chrono::system_clock::time_point tp) noexcept
        -> std::string_view
    {
        using namespace std::chrono;
        const auto sec = floor<seconds>(tp);
        if (!has_cached_sec || sec != cached_sec)
        {
            const auto day = floor<days>(sec);
            const year_month_day ymd{day};
            auto rem = sec - day;
            const auto h = floor<hours>(rem);
            rem -= h;
            const auto m = floor<minutes>(rem);
            rem -= m;
            const auto s = floor<seconds>(rem);

            const auto y = static_cast<int>(ymd.year());
            const auto mo = static_cast<unsigned>(ymd.month());
            const auto d = static_cast<unsigned>(ymd.day());
            const auto hh = static_cast<unsigned>(h.count());
            const auto mm = static_cast<unsigned>(m.count());
            const auto ss = static_cast<unsigned>(s.count());

            auto write2 = [](char* dst, unsigned v) noexcept
            {
                dst[0] = static_cast<char>('0' + (v / 10U) % 10U);
                dst[1] = static_cast<char>('0' + (v % 10U));
            };
            const auto ay = static_cast<unsigned>(y < 0 ? -y : y);
            sec_prefix[0] = static_cast<char>('0' + (ay / 1000U) % 10U);
            sec_prefix[1] = static_cast<char>('0' + (ay / 100U) % 10U);
            sec_prefix[2] = static_cast<char>('0' + (ay / 10U) % 10U);
            sec_prefix[3] = static_cast<char>('0' + (ay % 10U));
            sec_prefix[4] = '-';
            write2(sec_prefix + 5, mo);
            sec_prefix[7] = '-';
            write2(sec_prefix + 8, d);
            sec_prefix[10] = ' ';
            write2(sec_prefix + 11, hh);
            sec_prefix[13] = ':';
            write2(sec_prefix + 14, mm);
            sec_prefix[16] = ':';
            write2(sec_prefix + 17, ss);
            sec_prefix[19] = '.';

            cached_sec = sec;
            has_cached_sec = true;
        }

        const auto ms = static_cast<unsigned>(
            duration_cast<milliseconds>(tp - sec).count());
        std::memcpy(ts_buf, sec_prefix, 20U);
        ts_buf[20] = static_cast<char>('0' + (ms / 100U) % 10U);
        ts_buf[21] = static_cast<char>('0' + (ms / 10U) % 10U);
        ts_buf[22] = static_cast<char>('0' + (ms % 10U));
        return std::string_view{ts_buf, 23U};
    }

    auto format_thread_id(std::size_t hash) noexcept -> std::string_view
    {
        const auto [ptr, ec] = std::to_chars(tid_buf, tid_buf + sizeof(tid_buf), hash);
        if (ec != std::errc{})
            return {};
        return std::string_view{tid_buf, static_cast<std::size_t>(ptr - tid_buf)};
    }

    auto format_source(const log_event& event) -> std::string_view
    {
        if (!event.has_source || event.source_file == nullptr)
            return {};
        source_buf.clear();
        source_buf.append(filename(event.source_file));
        source_buf.push_back(':');
        char line_num[16];
        const auto [ptr, ec] =
            std::to_chars(line_num, line_num + sizeof(line_num), event.source_line);
        if (ec == std::errc{})
            source_buf.append(line_num, static_cast<std::size_t>(ptr - line_num));
        return source_buf;
    }
};

void append_json_escaped(std::string& out, std::string_view text)
{
    static constexpr char hex[] = "0123456789abcdef";
    for (const char c : text)
    {
        switch (c)
        {
        case '"':
            out.append("\\\"");
            break;
        case '\\':
            out.append("\\\\");
            break;
        case '\n':
            out.append("\\n");
            break;
        case '\r':
            out.append("\\r");
            break;
        case '\t':
            out.append("\\t");
            break;
        default:
        {
            const auto uc = static_cast<unsigned char>(c);
            if (uc < 0x20U)
            {
                char esc[6] = {'\\', 'u', '0', '0',
                    hex[(uc >> 4U) & 0x0FU], hex[uc & 0x0FU]};
                out.append(esc, 6U);
            }
            else
            {
                out.push_back(c);
            }
            break;
        }
        }
    }
}

auto can_enable_ansi() -> bool
{
#ifdef _WIN32
    HANDLE handle = GetStdHandle(STD_ERROR_HANDLE);
    DWORD mode{};
    return handle != INVALID_HANDLE_VALUE && GetConsoleMode(handle, &mode) &&
        SetConsoleMode(handle, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
#else
    return true;
#endif
}

void sink(logger_state& s, const log_event& event, std::string_view ts,
    std::string_view tid, std::string_view src, std::string& line)
{
    line.clear();
    const auto lv = level_name(event.severity);
    if (event.format == output_format::json)
    {
        line.append(R"({"timestamp":")");
        line.append(ts);
        line.append(R"(","level":")");
        line.append(lv);
        line.append(R"(","thread":")");
        line.append(tid);
        if (event.has_source)
        {
            line.append(R"(","source":")");
            line.append(src);
        }
        line.append(R"(","message":")");
        append_json_escaped(line, event.message);
        line.append(R"("})");
    }
    else
    {
        line.push_back('[');
        line.append(ts);
        line.append("] [");
        line.append(lv);
        line.append("] [");
        line.append(tid);
        if (event.has_source)
        {
            line.append("] [");
            line.append(src);
        }
        line.append("] ");
        line.append(event.message);
    }
    line.push_back('\n');

    if (s.console)
        std::fwrite(line.data(), 1U, line.size(), stderr);
    if (s.file.is_open())
        s.file.write(line.data(), static_cast<std::streamsize>(line.size()));
}

auto snapshot_observers(logger_state& s) -> std::vector<observer>
{
    concurrent_containers::shared_latch_guard lock{s.config_latch};
    std::vector<observer> result;
    result.reserve(s.observers.size());
    for (const auto& [identifier, callback] : s.observers)
    {
        (void)identifier;
        result.push_back(callback);
    }
    return result;
}

void notify_observers(const log_event& event, std::string_view tid,
    std::string_view src, const std::vector<observer>& observers) noexcept
{
    if (observers.empty())
        return;
    const log_record record{
        .severity = event.severity,
        .message = event.message,
        .source = src,
        .thread_id = tid,
        .trace_id = event.trace_id,
        .span_id = event.span_id,
        .observed_at = event.observed_at};
    for (const auto& callback : observers)
    {
        try
        {
            callback(record);
        }
        catch (...)
        {
            // Observer failure must not interrupt the logger worker.
        }
    }
}

void worker_loop(std::stop_token token)
{
    auto& s = state();
    worker_formatter fmt;
    std::stop_callback wake_on_stop{token, [&s]
        {
            s.work_epoch.fetch_add(1U, std::memory_order_release);
            s.work_epoch.notify_all();
        }};
    for (;;)
    {
        while (auto event = s.queue.try_dequeue())
        {
            s.queued.fetch_sub(1U, std::memory_order_release);
            s.active_writes.fetch_add(1U, std::memory_order_acq_rel);
            const auto ts = fmt.format_timestamp(event->observed_at);
            const auto tid = fmt.format_thread_id(event->thread_hash);
            const auto src = fmt.format_source(*event);
            {
                concurrent_containers::exclusive_latch_guard lock{
                    s.config_latch};
                sink(s, *event, ts, tid, src, fmt.line_buf);
            }
            if (s.has_observers.load(std::memory_order_acquire))
            {
                try
                {
                    notify_observers(*event, tid, src, snapshot_observers(s));
                }
                catch (...)
                {
                    // Allocation while snapshotting observers is non-fatal.
                }
            }
            s.active_writes.fetch_sub(1U, std::memory_order_release);
        }
        if (s.queued.load(std::memory_order_acquire) == 0U &&
            s.active_writes.load(std::memory_order_acquire) == 0U)
        {
            s.drain_epoch.fetch_add(1U, std::memory_order_release);
            s.drain_epoch.notify_all();
        }
        if ((token.stop_requested() || s.stopping.load(std::memory_order_acquire)) &&
            s.queued.load(std::memory_order_acquire) == 0U)
            break;

        const auto observed = s.work_epoch.load(std::memory_order_acquire);
        if (s.queued.load(std::memory_order_acquire) == 0U)
            s.work_epoch.wait(observed, std::memory_order_relaxed);
    }
    s.drain_epoch.fetch_add(1U, std::memory_order_release);
    s.drain_epoch.notify_all();
}

void ensure_worker()
{
    auto& s = state();
    if (s.worker_running.load(std::memory_order_acquire))
        return;
    concurrent_containers::exclusive_latch_guard lock{s.lifecycle_latch};
    if (s.worker.joinable())
    {
        s.worker_running.store(true, std::memory_order_release);
        return;
    }
    s.stopping.store(false, std::memory_order_release);
    s.worker = std::jthread([](std::stop_token token)
        {
            worker_loop(token);
        });
    s.worker_running.store(true, std::memory_order_release);
}

void stop_worker()
{
    auto& s = state();
    concurrent_containers::exclusive_latch_guard lock{s.lifecycle_latch};
    s.worker_running.store(false, std::memory_order_release);
    if (!s.worker.joinable())
        return;
    s.stopping.store(true, std::memory_order_release);
    s.work_epoch.fetch_add(1U, std::memory_order_release);
    s.work_epoch.notify_all();
    s.worker.request_stop();
    s.worker.join();
}

auto is_enabled(level lv) noexcept -> bool
{
    const auto threshold = state().threshold.load(std::memory_order_relaxed);
    return threshold != level::off && lv >= threshold;
}

void enqueue_log(level value, bool has_source, const char* file,
    std::uint32_t line, std::string_view message,
    std::string_view trace_id, std::string_view span_id)
{
    auto& s = state();
    const auto threshold = s.threshold.load(std::memory_order_relaxed);
    if (value < threshold || threshold == level::off)
        return;
    const auto event_format = s.format.load(std::memory_order_relaxed);

    if (!s.worker_running.load(std::memory_order_acquire))
        ensure_worker();

    const auto queued = s.queued.fetch_add(1U, std::memory_order_acq_rel);
    const auto configured_limit =
        s.queue_limit.load(std::memory_order_acquire);
    const auto limit = configured_limit < s.queue.capacity()
        ? configured_limit
        : s.queue.capacity();
    if (queued >= limit)
    {
        s.queued.fetch_sub(1U, std::memory_order_release);
        s.dropped.fetch_add(1U, std::memory_order_relaxed);
        return;
    }

    log_event ev;
    ev.severity = value;
    ev.format = event_format;
    ev.has_source = has_source;
    ev.source_line = line;
    ev.source_file = file;
    ev.thread_hash = current_thread_hash();
    ev.observed_at = std::chrono::system_clock::now();
    ev.message.assign(message);
    if (!trace_id.empty())
        ev.trace_id.assign(trace_id);
    if (!span_id.empty())
        ev.span_id.assign(span_id);

    if (!s.queue.try_enqueue(std::move(ev)))
    {
        s.queued.fetch_sub(1U, std::memory_order_release);
        s.dropped.fetch_add(1U, std::memory_order_relaxed);
        return;
    }
    s.work_epoch.fetch_add(1U, std::memory_order_release);
    s.work_epoch.notify_one();
}

void write_log(level value, std::string_view message,
    const std::source_location& location)
{
    enqueue_log(value, true, location.file_name(),
        static_cast<std::uint32_t>(location.line()), message, {}, {});
}

void write_log_no_src(level value, std::string_view message)
{
    enqueue_log(value, false, nullptr, 0U, message, {}, {});
}

void write_log_with_correlation(level value, log_correlation correlation,
    std::string_view message, const std::source_location& location)
{
    enqueue_log(value, true, location.file_name(),
        static_cast<std::uint32_t>(location.line()), message,
        correlation.trace_id, correlation.span_id);
}

} // namespace logger::detail

namespace logger {

auto parse_level(std::string_view name) noexcept -> std::optional<level>
{
    const auto& names = detail::level_names;
    const auto entry = std::ranges::find(names, name);
    if (entry == names.end())
        return std::nullopt;
    return static_cast<level>(entry - names.begin());
}

void init(const std::string& name, level value, output_format format)
{
    auto& s = detail::state();
    concurrent_containers::exclusive_latch_guard lock{s.config_latch};
    s.name = name;
    s.threshold.store(value, std::memory_order_release);
    s.format.store(format, std::memory_order_release);
    s.console = true;
    s.ansi = format == output_format::text && detail::can_enable_ansi();
    if (s.file.is_open())
        s.file.close();
    detail::ensure_worker();
}

void init_with_file(const std::string& name, const std::string& path,
    level value, output_format format, bool echo_console)
{
    init(name, value, format);
    auto& s = detail::state();
    concurrent_containers::exclusive_latch_guard lock{s.config_latch};
    s.console = echo_console;
    s.file.open(path, std::ios::app);
}

void set_level(level value)
{
    auto& s = detail::state();
    concurrent_containers::exclusive_latch_guard lock{s.config_latch};
    s.threshold.store(value, std::memory_order_release);
}

void set_format(output_format value)
{
    auto& s = detail::state();
    concurrent_containers::exclusive_latch_guard lock{s.config_latch};
    s.format.store(value, std::memory_order_release);
    s.ansi = value == output_format::text && detail::can_enable_ansi();
}

void set_console_enabled(bool enabled)
{
    auto& s = detail::state();
    concurrent_containers::exclusive_latch_guard lock{s.config_latch};
    s.console = enabled;
}

auto set_file_output(const std::string& path, bool append) -> bool
{
    auto& s = detail::state();
    concurrent_containers::exclusive_latch_guard lock{s.config_latch};
    if (s.file.is_open())
        s.file.close();
    s.file.open(path, append ? std::ios::app : std::ios::trunc);
    return s.file.is_open();
}

void disable_file_output()
{
    auto& s = detail::state();
    concurrent_containers::exclusive_latch_guard lock{s.config_latch};
    if (s.file.is_open())
    {
        s.file.flush();
        s.file.close();
    }
}

void set_async_queue_limit(std::size_t limit)
{
    auto& s = detail::state();
    const auto bounded = std::clamp(std::max<std::size_t>(limit, 1024U),
        std::size_t{1024U}, s.queue.capacity());
    s.queue_limit.store(bounded, std::memory_order_release);
}

auto dropped_messages() -> std::uint64_t
{
    return detail::state().dropped.load(std::memory_order_acquire);
}

void log(level severity, log_correlation correlation, std::string_view message,
    const std::source_location& location)
{
    detail::write_log_with_correlation(severity, correlation, message, location);
}

auto add_observer(observer callback) -> observer_id
{
    if (!callback)
        return 0;
    auto& s = detail::state();
    concurrent_containers::exclusive_latch_guard lock{s.config_latch};
    const auto identifier = s.next_observer_id++;
    if (identifier == 0)
        return 0;
    try
    {
        s.observers.emplace_back(identifier, std::move(callback));
        s.has_observers.store(true, std::memory_order_release);
        return identifier;
    }
    catch (...)
    {
        return 0;
    }
}

void remove_observer(observer_id identifier) noexcept
{
    if (identifier == 0)
        return;
    auto& s = detail::state();
    concurrent_containers::exclusive_latch_guard lock{s.config_latch};
    std::erase_if(s.observers, [identifier](const auto& item)
        {
            return item.first == identifier;
        });
    s.has_observers.store(!s.observers.empty(), std::memory_order_release);
}

void flush()
{
    auto& s = detail::state();
    for (;;)
    {
        if (s.queued.load(std::memory_order_acquire) == 0U &&
            s.active_writes.load(std::memory_order_acquire) == 0U)
            break;
        const auto observed = s.drain_epoch.load(std::memory_order_acquire);
        s.work_epoch.fetch_add(1U, std::memory_order_release);
        s.work_epoch.notify_one();
        if (s.queued.load(std::memory_order_acquire) != 0U ||
            s.active_writes.load(std::memory_order_acquire) != 0U)
            s.drain_epoch.wait(observed, std::memory_order_relaxed);
    }
    concurrent_containers::exclusive_latch_guard lock{s.config_latch};
    if (s.file.is_open())
        s.file.flush();
}

void shutdown()
{
    flush();
    detail::stop_worker();
    disable_file_output();
}

trace::trace(std::string_view message, const std::source_location& location)
{
    detail::write_log(level::trace, message, location);
}

debug::debug(std::string_view message, const std::source_location& location)
{
    detail::write_log(level::debug, message, location);
}

info::info(std::string_view message, const std::source_location& location)
{
    detail::write_log(level::info, message, location);
}

warn::warn(std::string_view message, const std::source_location& location)
{
    detail::write_log(level::warn, message, location);
}

error::error(std::string_view message, const std::source_location& location)
{
    detail::write_log(level::error, message, location);
}

critical::critical(std::string_view message,
    const std::source_location& location)
{
    detail::write_log(level::critical, message, location);
}
} // namespace logger
