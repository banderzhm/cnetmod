# HTTP 编译期类型注入提取器（Typed Extractors）

> 零运行时反射、零样板代码的 C++23 类型驱动 HTTP Handler：`path<T>`、`query<T>`、`header`、`state<T>`、`background` 与开放式 `from_request<T>`。

**模块导入**: `import cnetmod.protocol.http.extractors;`
**源码**: `src/protocol/http/server/extractors.cppm`
**单测**: `testing/tests/test_http_extractors.cpp`

---

## 核心组件

| 类型 / 工具 | 用途 | 失败行为 |
|---|---|---|
| `path<T>` | 提取单参数路由的唯一路径参数（如 `/posts/:id`） | 自动返回 `400 Bad Request` JSON |
| `path<T, "name">` | 按名提取多参数路由的指定路径参数（支持 `std::from_chars` 整型/浮点、`std::string`、`std::string_view`、`bool`） | 自动返回 `400 Bad Request` JSON |
| `query<T, "name">` | 提取必填 URL 查询参数 | 缺失或格式非法返回 `400` JSON |
| `query<std::optional<T>, "name">` | 提取可选 URL 查询参数 | 缺失返回 `std::nullopt`；格式非法返回 `400` |
| `header<"Name">` | 提取指定 HTTP 请求头（返回 `std::string_view`） | 缺失返回空视图 |
| `state<T>` | 按类型提取通过 `typed_router::provide()` / `emplace()` 注入的服务或请求级 `request_scope` 依赖 | 未注册返回 `500 Internal Server Error` JSON |
| `background` | 绑定当前 `req.io_ctx()` 的后台协程调度器；`bg.dispatch(...)` 内置 `spawn_guarded` 异常隔离与按值协程帧托管 | 后台异常自动记入 `logger::error`，不终止进程 |
| `json_response` / `text_response` | Handler 直接返回值类型（`ok` / `created` / `accepted`），免手写 `req.json(...)` | 支持 `std::expected<R, extraction_error>` 返回自定义错误码 |

---

## 标准用法（`typed_router`）

```cpp
import std;
import cnetmod.coro;
import cnetmod.protocol.http;
import cnetmod.protocol.http.extractors;

namespace cn = cnetmod;
using namespace cnetmod::http;

router base;
typed_router app{base};
app.provide(post_repo);
app.provide(redis_board);

// POST /posts/:id/like —— 先秒回 202，后台异步协程处理事件
app.post("/posts/:id/like", [](
    path<std::int64_t>     id,
    state<post_repository> posts,
    state<redis_board>     board,
    background             bg
) -> cn::task<json_response> {
    co_await posts->increment_like(*id);
    auto score = co_await board->zincrby("leaderboard", 1, *id);

    // 传入捕获协程 lambda 无需末尾 IIFE `()`，内部按值托管协程帧，杜绝悬空引用
    bg.dispatch([posts, post_id = *id]() -> cn::task<void> {
        co_await posts->publish_like_event(post_id);
    });

    co_return json_response::accepted(
        std::format(R"({{"post_id":{},"likes":{}}})", *id, score));
});

// GET /leaderboard?top=10
app.get("/leaderboard", [](
    query<std::optional<int>, "top"> top,
    state<post_repository>           posts,
    state<redis_board>               board
) -> cn::task<json_response> {
    auto ids  = co_await board->top_ids("leaderboard", top->value_or(10));
    auto rows = co_await posts->find_by_ids(ids);
    co_return json_response::ok(serialize_leaderboard(rows));
});
```

---

## 自定义提取器（`from_request<T>`）

业务层可为任意领域对象（如认证用户、租户上下文、Repository 门面）特化 `cnetmod::http::from_request<T>`：

```cpp
struct auth_user { std::string name; };

template <>
struct cnetmod::http::from_request<auth_user>
{
    static auto extract(request_context& req)
        -> std::expected<auth_user, extraction_error>
    {
        auto token = req.get_header("X-User");
        if (token.empty())
            return std::unexpected(extraction_error{status::unauthorized, "missing X-User"});
        return auth_user{std::string(token)};
    }
};
```

---

## 最佳实践（Do / Don't）

| Do | Don't |
|---|---|
| 业务 CRUD、聚合查询、异步通知接口优先使用 `typed_router` + 提取器 | 在业务 Handler 中反复手写 `std::stoll(std::string(req.param("id")))` |
| 后台异步任务使用 `bg.dispatch([val = ...]() -> task<void> { ... })` 按值捕获 | 在 `bg.dispatch(...)` 中按引用捕获请求局部变量或 `request_context&`（请求返回后即销毁） |
| 极致跑分或静态纯文本热路径继续使用 `router::get_sync` / `get_prepared` | 把 `typed_router` 套在不需要参数解析的基准测试空响应路径上 |
