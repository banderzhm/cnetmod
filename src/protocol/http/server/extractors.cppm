module;

#include <cnetmod/config.hpp>

export module cnetmod.protocol.http.extractors;

import std;
import cnetmod.core.log;
import cnetmod.coro.task;
import cnetmod.coro.spawn;
import cnetmod.io.io_context;
import cnetmod.protocol.http;

export namespace cnetmod::http {

/**
 * @brief Compile-time fixed string for C++23 non-type template parameters
 *        used by named HTTP extractors such as `path<int64_t, "id">`.
 */
template <std::size_t N>
struct fixed_string
{
    char data[N]{};

    constexpr fixed_string(const char (&str)[N]) noexcept
    {
        for (std::size_t i = 0; i < N; ++i)
            data[i] = str[i];
    }

    [[nodiscard]] constexpr auto view() const noexcept -> std::string_view
    {
        return {data, N > 0 ? N - 1 : 0};
    }

    [[nodiscard]] constexpr auto empty() const noexcept -> bool
    {
        return N <= 1;
    }
};

/**
 * @brief Structured HTTP extraction or handler error converted automatically
 *        into a JSON error response.
 */
struct extraction_error
{
    int status_code = status::bad_request;
    std::string message;
};

/**
 * @brief Typed JSON response returned directly from extractor-based handlers.
 */
struct json_response
{
    std::string body;
    int status_code = status::ok;

    static auto ok(std::string payload) -> json_response
    {
        return {std::move(payload), status::ok};
    }

    static auto created(std::string payload) -> json_response
    {
        return {std::move(payload), status::created};
    }

    static auto accepted(std::string payload) -> json_response
    {
        return {std::move(payload), status::accepted};
    }
};

/**
 * @brief Typed plain-text response returned directly from extractor-based handlers.
 */
struct text_response
{
    std::string body;
    int status_code = status::ok;
};

namespace detail {

template <typename T>
struct is_optional : std::false_type {};

template <typename T>
struct is_optional<std::optional<T>> : std::true_type {};

template <typename T>
inline constexpr bool is_optional_v = is_optional<std::remove_cvref_t<T>>::value;

template <typename T>
[[nodiscard]] auto parse_scalar(std::string_view raw, std::string_view field_name)
    -> std::expected<T, extraction_error>
{
    if constexpr (std::same_as<T, std::string>)
    {
        return std::string(raw);
    }
    else if constexpr (std::same_as<T, std::string_view>)
    {
        return raw;
    }
    else if constexpr (std::same_as<T, bool>)
    {
        if (raw == "true" || raw == "1")
            return true;
        if (raw == "false" || raw == "0")
            return false;
        return std::unexpected(extraction_error{
            status::bad_request,
            std::format("invalid boolean parameter '{}'", field_name)});
    }
    else if constexpr (std::integral<T> || std::floating_point<T>)
    {
        T value{};
        const char* first = raw.data();
        const char* last = raw.data() + raw.size();
        auto [ptr, ec] = std::from_chars(first, last, value);
        if (ec != std::errc{} || ptr != last)
        {
            return std::unexpected(extraction_error{
                status::bad_request,
                std::format("invalid numeric parameter '{}'", field_name)});
        }
        return value;
    }
    else
    {
        static_assert(!sizeof(T), "Unsupported scalar type for HTTP extractor");
    }
}

[[nodiscard]] inline auto find_query_param(std::string_view query_string,
    std::string_view name) noexcept -> std::optional<std::string_view>
{
    std::size_t pos = 0;
    while (pos < query_string.size())
    {
        const auto amp = query_string.find('&', pos);
        const auto pair = (amp == std::string_view::npos)
            ? query_string.substr(pos)
            : query_string.substr(pos, amp - pos);
        const auto eq = pair.find('=');
        const auto key = (eq == std::string_view::npos) ? pair : pair.substr(0, eq);
        if (key == name)
        {
            return (eq == std::string_view::npos)
                ? std::string_view{}
                : pair.substr(eq + 1);
        }
        if (amp == std::string_view::npos)
            break;
        pos = amp + 1;
    }
    return std::nullopt;
}

inline auto escape_json_string(std::string_view input) -> std::string
{
    std::string out;
    out.reserve(input.size() + 8);
    for (const char ch : input)
    {
        switch (ch)
        {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: out.push_back(ch); break;
        }
    }
    return out;
}

inline void write_extraction_error(request_context& req, const extraction_error& err)
{
    req.json_owned(err.status_code,
        std::format(R"({{"error":"{}"}})", escape_json_string(err.message)));
}

/**
 * @brief Lightweight type-indexed service bag attached to a typed_router.
 */
class service_bag
{
public:
    template <typename T>
    void provide(std::shared_ptr<T> service)
    {
        if (!service)
            throw std::invalid_argument("provided service cannot be null");
        entries_.insert_or_assign(std::type_index{typeid(T)}, std::move(service));
    }

    template <typename T>
    [[nodiscard]] auto find() const noexcept -> T*
    {
        const auto it = entries_.find(std::type_index{typeid(T)});
        return it == entries_.end() ? nullptr : static_cast<T*>(it->second.get());
    }

private:
    std::unordered_map<std::type_index, std::shared_ptr<void>> entries_;
};

template <typename Fn>
struct handler_traits : handler_traits<decltype(&std::remove_cvref_t<Fn>::operator())> {};

template <typename C, typename R, typename... Args>
struct handler_traits<R (C::*)(Args...) const>
{
    using return_type = R;
    using args_tuple = std::tuple<Args...>;
};

template <typename C, typename R, typename... Args>
struct handler_traits<R (C::*)(Args...)>
{
    using return_type = R;
    using args_tuple = std::tuple<Args...>;
};

template <typename R, typename... Args>
struct handler_traits<R (*)(Args...)>
{
    using return_type = R;
    using args_tuple = std::tuple<Args...>;
};

template <typename T>
struct unwrap_task
{
    static constexpr bool is_task = false;
    using value_type = T;
};

template <typename T>
struct unwrap_task<task<T>>
{
    static constexpr bool is_task = true;
    using value_type = T;
};

} // namespace detail

/**
 * @brief Extracts a typed path parameter from the matched route.
 *
 * When `Name` is omitted, extracts the single route parameter automatically.
 * For routes with multiple parameters, specify the name explicitly:
 * `path<std::int64_t, "id">`.
 */
template <typename T, fixed_string Name = "">
class path
{
public:
    explicit path(T value) noexcept(std::is_nothrow_move_constructible_v<T>)
        : value_(std::move(value)) {}

    [[nodiscard]] auto operator*() const noexcept -> const T& { return value_; }
    [[nodiscard]] auto operator*() noexcept -> T& { return value_; }
    [[nodiscard]] auto operator->() const noexcept -> const T* { return &value_; }
    [[nodiscard]] auto operator->() noexcept -> T* { return &value_; }
    [[nodiscard]] auto value() const noexcept -> const T& { return value_; }

private:
    T value_;
};

/**
 * @brief Extracts a typed URL query parameter (`?key=value`).
 *
 * Wrap `T` in `std::optional<U>` for optional query parameters.
 */
template <typename T, fixed_string Name>
class query
{
public:
    explicit query(T value) noexcept(std::is_nothrow_move_constructible_v<T>)
        : value_(std::move(value)) {}

    [[nodiscard]] auto operator*() const noexcept -> const T& { return value_; }
    [[nodiscard]] auto operator*() noexcept -> T& { return value_; }
    [[nodiscard]] auto operator->() const noexcept -> const T* { return &value_; }
    [[nodiscard]] auto operator->() noexcept -> T* { return &value_; }
    [[nodiscard]] auto value() const noexcept -> const T& { return value_; }

private:
    T value_;
};

/**
 * @brief Extracts an HTTP request header by name.
 */
template <fixed_string Name>
class header
{
public:
    explicit header(std::string_view value) noexcept : value_(value) {}

    [[nodiscard]] auto operator*() const noexcept -> std::string_view { return value_; }
    [[nodiscard]] auto value() const noexcept -> std::string_view { return value_; }
    [[nodiscard]] auto empty() const noexcept -> bool { return value_.empty(); }

private:
    std::string_view value_;
};

/**
 * @brief Extracts a shared application service or request-scoped dependency
 *        registered on `typed_router` or `request_scope`.
 */
template <typename T>
class state
{
public:
    explicit state(T* ptr) noexcept : ptr_(ptr) {}

    [[nodiscard]] auto operator*() const noexcept -> T& { return *ptr_; }
    [[nodiscard]] auto operator->() const noexcept -> T* { return ptr_; }
    [[nodiscard]] auto get() const noexcept -> T* { return ptr_; }

private:
    T* ptr_{};
};

/**
 * @brief Lightweight background task dispatcher bound to the request's event loop.
 *
 * Enables "respond first, process in background" endpoints without boilerplate
 * IIFE lambdas or unhandled coroutine termination.
 */
class background
{
public:
    explicit background(io_context& ctx) noexcept : ctx_(&ctx) {}

    /// Dispatches a fire-and-forget coroutine with automatic exception logging.
    void dispatch(task<void> work) const
    {
        cnetmod::spawn_guarded(*ctx_, std::move(work), [](std::exception_ptr ep) noexcept {
            try
            {
                if (ep)
                    std::rethrow_exception(ep);
            }
            catch (const std::exception& ex)
            {
                logger::error("background task failed: {}", ex.what());
            }
            catch (...)
            {
                logger::error("background task failed with unknown exception");
            }
        });
    }

    /// Dispatches a zero-argument coroutine factory without IIFE `()` syntax.
    /// Captures the factory by value inside an owning coroutine frame so
    /// lambda captures remain alive until the background coroutine completes.
    template <typename Factory>
    requires std::invocable<Factory> &&
             std::same_as<std::invoke_result_t<Factory>, task<void>>
    void dispatch(Factory&& factory) const
    {
        dispatch(run_owned_factory(std::forward<Factory>(factory)));
    }

    [[nodiscard]] auto io_ctx() const noexcept -> io_context& { return *ctx_; }

private:
    template <typename Factory>
    static auto run_owned_factory(Factory factory) -> task<void>
    {
        co_await std::invoke(factory);
    }

    io_context* ctx_{};
};

/**
 * @brief Open customization point for extracting custom types from an HTTP request.
 *
 * Specialize `from_request<MyType>` to inject domain objects (e.g. authenticated
 * principals, tenant contexts, or repository handles) directly into handler signatures.
 */
template <typename T>
struct from_request;

template <typename T, fixed_string Name>
struct from_request<path<T, Name>>
{
    static auto extract(request_context& req)
        -> std::expected<path<T, Name>, extraction_error>
    {
        std::string_view raw;
        std::string_view field = Name.view();
        if constexpr (!Name.empty())
        {
            raw = req.param(Name.view());
            if (raw.empty())
            {
                return std::unexpected(extraction_error{
                    status::bad_request,
                    std::format("missing path parameter '{}'", Name.view())});
            }
        }
        else
        {
            const auto& p = req.params();
            if (p.param_count() != 1)
            {
                return std::unexpected(extraction_error{
                    status::bad_request,
                    "unnamed path<T> requires exactly one route parameter"});
            }
            if (p.inline_count == 1)
            {
                field = p.inline_named[0].key;
                raw = p.inline_named[0].value;
            }
            else
            {
                field = p.named.begin()->first;
                raw = p.named.begin()->second;
            }
        }

        auto parsed = detail::parse_scalar<T>(raw, field);
        if (!parsed)
            return std::unexpected(std::move(parsed.error()));
        return path<T, Name>{std::move(*parsed)};
    }
};

template <typename T, fixed_string Name>
struct from_request<query<T, Name>>
{
    static auto extract(request_context& req)
        -> std::expected<query<T, Name>, extraction_error>
    {
        const auto raw = detail::find_query_param(req.query_string(), Name.view());
        if constexpr (detail::is_optional_v<T>)
        {
            using inner_t = typename T::value_type;
            if (!raw || raw->empty())
                return query<T, Name>{std::nullopt};
            auto parsed = detail::parse_scalar<inner_t>(*raw, Name.view());
            if (!parsed)
                return std::unexpected(std::move(parsed.error()));
            return query<T, Name>{T{std::move(*parsed)}};
        }
        else
        {
            if (!raw)
            {
                return std::unexpected(extraction_error{
                    status::bad_request,
                    std::format("missing query parameter '{}'", Name.view())});
            }
            auto parsed = detail::parse_scalar<T>(*raw, Name.view());
            if (!parsed)
                return std::unexpected(std::move(parsed.error()));
            return query<T, Name>{std::move(*parsed)};
        }
    }
};

template <fixed_string Name>
struct from_request<header<Name>>
{
    static auto extract(request_context& req)
        -> std::expected<header<Name>, extraction_error>
    {
        return header<Name>{req.get_header(Name.view())};
    }
};

template <typename T>
struct from_request<state<T>>
{
    static auto extract(request_context& req)
        -> std::expected<state<T>, extraction_error>
    {
        if (const auto* bag = req.scope().find<detail::service_bag>())
        {
            if (auto* ptr = bag->find<T>())
                return state<T>{ptr};
        }
        if constexpr (std::is_const_v<T>)
        {
            using base_t = std::remove_const_t<T>;
            if (const auto* ptr = req.scope().find<base_t>())
                return state<T>{ptr};
        }
        return std::unexpected(extraction_error{
            status::internal_server_error,
            "requested service state is not registered"});
    }
};

template <>
struct from_request<background>
{
    static auto extract(request_context& req)
        -> std::expected<background, extraction_error>
    {
        return background{req.io_ctx()};
    }
};

namespace detail {

template <typename Arg>
auto extract_one(request_context& req)
{
    using bare = std::remove_cvref_t<Arg>;
    if constexpr (std::same_as<bare, request_context>)
    {
        return std::expected<request_context*, extraction_error>{&req};
    }
    else
    {
        return from_request<bare>::extract(req);
    }
}

template <typename Arg, typename Extracted>
decltype(auto) forward_extracted(Extracted& value)
{
    using bare = std::remove_cvref_t<Arg>;
    if constexpr (std::same_as<bare, request_context>)
        return **value;
    else
        return std::move(*value);
}

template <typename R>
void apply_handler_result(request_context& req, R&& result)
{
    using bare = std::remove_cvref_t<R>;
    if constexpr (std::same_as<bare, json_response>)
    {
        req.json_owned(result.status_code, std::move(result.body));
    }
    else if constexpr (std::same_as<bare, text_response>)
    {
        req.text(result.status_code, result.body);
    }
    else if constexpr (std::same_as<bare, std::string>)
    {
        req.text(status::ok, result);
    }
    else if constexpr (std::same_as<bare, response>)
    {
        req.resp() = std::move(result);
    }
    else
    {
        static_assert(!sizeof(bare), "Unsupported handler return type");
    }
}

template <typename R>
void apply_expected_result(request_context& req,
    std::expected<R, extraction_error>&& result)
{
    if (!result)
    {
        write_extraction_error(req, result.error());
        return;
    }
    if constexpr (!std::same_as<R, void>)
        apply_handler_result(req, std::move(*result));
}

template <typename T>
struct is_expected_error : std::false_type {};

template <typename R>
struct is_expected_error<std::expected<R, extraction_error>> : std::true_type {};

template <typename Fn, typename... Args, std::size_t... Is>
auto invoke_with_extractors(const Fn& fn, request_context& req,
    std::tuple<Args...>*, std::index_sequence<Is...>) -> task<void>
{
    auto extracted = std::make_tuple(extract_one<Args>(req)...);

    std::optional<extraction_error> first_err;
    auto check = [&](auto& item) {
        if (!first_err && !item)
            first_err = item.error();
    };
    (check(std::get<Is>(extracted)), ...);

    if (first_err)
    {
        write_extraction_error(req, *first_err);
        co_return;
    }

    using raw_ret = typename handler_traits<Fn>::return_type;
    static_assert(unwrap_task<raw_ret>::is_task,
        "Typed HTTP handler must return cnetmod::task<R>");
    using value_t = typename unwrap_task<raw_ret>::value_type;

    if constexpr (std::same_as<value_t, void>)
    {
        co_await fn(forward_extracted<Args>(std::get<Is>(extracted))...);
    }
    else if constexpr (is_expected_error<std::remove_cvref_t<value_t>>::value)
    {
        auto res = co_await fn(forward_extracted<Args>(std::get<Is>(extracted))...);
        apply_expected_result(req, std::move(res));
    }
    else
    {
        auto res = co_await fn(forward_extracted<Args>(std::get<Is>(extracted))...);
        apply_handler_result(req, std::move(res));
    }
}

} // namespace detail

/**
 * @brief Wraps a typed coroutine handler into a standard `http::handler_fn`
 *        with zero-overhead compile-time parameter extraction.
 */
template <typename Fn>
[[nodiscard]] auto handle(Fn&& fn,
    std::shared_ptr<detail::service_bag> services = {}) -> handler_fn
{
    using decayed_fn = std::decay_t<Fn>;
    using args_tuple = typename detail::handler_traits<decayed_fn>::args_tuple;
    auto shared_fn = std::make_shared<decayed_fn>(std::forward<Fn>(fn));

    return [fn = std::move(shared_fn), services = std::move(services)](
        request_context& req) -> task<void> {
        if (services)
            req.scope().bind(services);
        co_await detail::invoke_with_extractors(
            *fn, req, static_cast<args_tuple*>(nullptr),
            std::make_index_sequence<std::tuple_size_v<args_tuple>>{});
    };
}

/**
 * @brief Fluent typed-route façade over `http::router` with automatic service
 *        injection for `state<T>` extractors.
 */
class typed_router
{
public:
    explicit typed_router(router& base)
        : router_(base), services_(std::make_shared<detail::service_bag>()) {}

    template <typename T>
    auto provide(std::shared_ptr<T> service) -> typed_router&
    {
        services_->provide(std::move(service));
        return *this;
    }

    template <typename T, typename... Args>
    auto emplace(Args&&... args) -> typed_router&
    {
        services_->provide(std::make_shared<T>(std::forward<Args>(args)...));
        return *this;
    }

    template <typename Fn>
    auto get(std::string_view pattern, Fn&& fn) -> typed_router&
    {
        router_.get(pattern, handle(std::forward<Fn>(fn), services_));
        return *this;
    }

    template <typename Fn>
    auto post(std::string_view pattern, Fn&& fn) -> typed_router&
    {
        router_.post(pattern, handle(std::forward<Fn>(fn), services_));
        return *this;
    }

    template <typename Fn>
    auto put(std::string_view pattern, Fn&& fn) -> typed_router&
    {
        router_.put(pattern, handle(std::forward<Fn>(fn), services_));
        return *this;
    }

    template <typename Fn>
    auto del(std::string_view pattern, Fn&& fn) -> typed_router&
    {
        router_.del(pattern, handle(std::forward<Fn>(fn), services_));
        return *this;
    }

    template <typename Fn>
    auto patch(std::string_view pattern, Fn&& fn) -> typed_router&
    {
        router_.patch(pattern, handle(std::forward<Fn>(fn), services_));
        return *this;
    }

    [[nodiscard]] auto underlying() noexcept -> router& { return router_; }

private:
    router& router_;
    std::shared_ptr<detail::service_bag> services_;
};

} // namespace cnetmod::http
