# cnetmod — C++23 networking framework for HTTP/3, WebSocket and gRPC

[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)

cnetmod is a C++23 networking framework and full-stack async protocol library for HTTP servers, API gateways, real-time services, and distributed backends. It unifies **HTTP/1.1, HTTP/2, HTTP/3 (QUIC), WebSocket, and gRPC**, alongside native async **PostgreSQL, MySQL, Redis, MongoDB, ClickHouse, Kafka, MQTT, AMQP, and Raft** on a single shared-nothing coroutine runtime (`io_uring`, `IOCP`, `kqueue`, `epoll`).

In the [December 29, 2026 HttpArena results](https://github.com/http-arena/HttpArena/pull/2117#issuecomment-8169158692), cnetmod ranked first in all seven protocol families in the default composite view of [PR #2117](https://github.com/http-arena/HttpArena/pull/2117).

[Quick start](#quick-start) · [Benchmarks](#benchmarks) · [Documentation](docs/en/README.md)

<p>
  <a href="https://github.com/banderzhm/cnetmod/actions/workflows/linux-clang.yml"><img src="https://img.shields.io/github/actions/workflow/status/banderzhm/cnetmod/linux-clang.yml?label=Linux" alt="Linux"></a>
  <a href="https://github.com/banderzhm/cnetmod/actions/workflows/macos-clang.yml"><img src="https://img.shields.io/github/actions/workflow/status/banderzhm/cnetmod/macos-clang.yml?label=macOS" alt="macOS"></a>
  <a href="https://github.com/banderzhm/cnetmod/actions/workflows/windows-msvc.yml"><img src="https://img.shields.io/github/actions/workflow/status/banderzhm/cnetmod/windows-msvc.yml?label=Windows" alt="Windows"></a>
  <a href="https://github.com/banderzhm/cnetmod/actions/workflows/develop.yml"><img src="https://img.shields.io/github/actions/workflow/status/banderzhm/cnetmod/develop.yml?branch=develop&label=Develop%20CI" alt="Develop CI"></a>
</p>

English | [简体中文](README_zh.md) | [llms.txt](llms.txt) | [Website](https://banderzhm.github.io/cnetmod/)

---

## Why cnetmod

- **Native C++23 Modules & Coroutines**: Built from the ground up with `import cnetmod.*;` and C++23 stackless coroutines—no legacy macro boilerplate, no callback pyramids, and clean structured concurrency.
- **Worker model** — Each worker has its own event loop. CPU affinity is optional and off by default.
- **One Runtime, Full Protocol Stack**: Build web services, API gateways, RPC backends, IoT brokers, and distributed services with one cohesive dependency instead of stitching together incompatible networking libraries.
- **Integration** — Use CMake components and the [coding guides](skill/SKILL.md) for the protocols you need.

---

## Benchmarks

### 1. HttpArena composite scores for PR #2117

The table combines multiple runs on a 64-core AMD Ryzen Threadripper PRO 3995WX. Each throughput figure applies to its named workload. The rankings reflect the PR snapshot and can change as the public board updates.

[HTTP/1.1](https://github.com/http-arena/HttpArena/pull/2117#issuecomment-8169158692) · [async](https://github.com/http-arena/HttpArena/pull/2117#issuecomment-8154277972) · [HTTP/3](https://github.com/http-arena/HttpArena/pull/2117#issuecomment-8143324206) · [WebSocket](https://github.com/http-arena/HttpArena/pull/2117#issuecomment-8148082215) · [gRPC](https://github.com/http-arena/HttpArena/pull/2117#issuecomment-8004152051) · [1M connections](https://github.com/http-arena/HttpArena/pull/2117#issuecomment-8152526781)

| Track / Protocol Family | Rank | Score | Verified Highlights |
|---|---:|---:|---|
| **HTTP/1.1** | **#1&nbsp;/&nbsp;55** | **6788.8** | `baseline-4096`: **4.32M req/s** · `async-32000`: **2.91M req/s** · `json-tls-4096`: **1.88M req/s** · `connections-1m`: **69 μs P99** |
| **HTTP/2** | **#1&nbsp;/&nbsp;23** | **2949.0** | `baseline-h2c` / `baseline-h2` / `static-h2` full-stack native H2 |
| **HTTP/3&nbsp;(QUIC)** | **#1&nbsp;/&nbsp;12** | **2000.0** | `baseline-h3-64`: **9.32M req/s** · `static-h3-64`: **1.06M req/s** |
| **WebSocket** | **#1&nbsp;/&nbsp;24** | **3000.0** | `echo-ws-4096`: **4.51M msg/s** · `echo-ws-pipeline-4096`: **68.5M msg/s** |
| **gRPC** | **#1&nbsp;/&nbsp;8** | **2000.0** | `unary-grpc-tls-256`: **7,343,896 req/s** |
| **Gateway** | **#1&nbsp;/&nbsp;5** | **3000.0** | Reverse-proxy & gateway workloads |
| **Database** | **#1&nbsp;/&nbsp;8** | **2000.0** | Native async database driver workloads |

### 2. Local Dual-Platform Benchmarks (Intel Core i9-14900K)

Same-machine, same-config (`oha`, 256 connections / 16×16 H2 streams, 3-run mean, 0 errors) comparison between **Windows Native (`IOCP` + VS 2026 MSVC 19.51)** and **WSL2 Linux (`io_uring` + Clang 23.1.7)** on **Intel Core i9-14900K**:

| Protocol / Workload | **Windows Native (`IOCP`, VS 2026)** | **WSL2 Linux (`io_uring`, Clang 23.1.7)** |
|---|---|---|
| **HTTP/2 (`h2c`, `16×16` streams)** | **1.77M req/s** (P99 **0.23 ms**, 16w) | **719K req/s** (8+8w) · **1.35M req/s** (16+16w) |
| **HTTPS/2 (`16×16` streams)** | **1.40M req/s** (P99 **0.28 ms**, 8w) | **644K req/s** (8+8w) · **1.11M req/s** (16+16w) |
| **HTTP/1.1 (`256` conns)** | **807K (8w) / 907K req/s (16w)** (P99 **0.70 ms**) | **1.50M req/s** (`oha` 16+16w) · **3.14M req/s** (C++ load gen 8+8w) |
| **HTTPS/1.1 (`256` conns)** | **555K req/s** (P99 **0.73 ms**, 8w) | **1.19M req/s** (`oha` 16+16w) |
| **Static Files (`12KB`) / Gzip JSON** | — *(Linux `io_uring` benchmark)* | **1.36M req/s (16.98 GB/s)** · **402K req/s** (`libdeflate`) |
| **WebSocket Echo (`bench_ws`)** | **580.9K avg / 627.7K peak msg/s** (`16/16`) | **70.1K avg / 72.8K peak msg/s** (`8/8` WSL2) |
| **MQTT QoS0 Broker (`bench_mqtt`, 0 dropped)** | **385.4K avg / 388.6K peak msg/s** | **1.23M avg / 1.38M peak msg/s** |
| **Raft Consensus (`bench_raft`)** | — *(Linux Release benchmark)* | **5.17M – 5.50M ops/s** single-node · **0.80M – 0.83M ops/s** 5-node |

---

## Protocol Suite

| Domain | Protocols | Production Capabilities |
|---|---|---|
| **Web & RPC** | `HTTP/1.1` · `HTTP/2` · `HTTP/3 (QUIC)` · `WebTransport` · `WebSocket` · `gRPC` | TLS 1.3 (BoringSSL), typed extractors, router & middleware, static files, Gzip / Brotli |
| **Databases & ORM** | `PostgreSQL` · `MySQL` · `Redis` · `MongoDB` · `ClickHouse` | Type-safe Entity ORM, MyBatis-style XML mappers, sharding, XA, RESP3 & Cluster |
| **Messaging & Streaming** | `Kafka` · `MQTT v3.1.1 / v5.0` · `AMQP 0-9-1` · `AMQP 1.0` | Broker & client, consumer groups, transactions, RabbitMQ & Artemis compatible |
| **Distributed Systems** | `Raft` | Leader election, log replication, snapshots, joint consensus, TLS / mTLS transport |
| **IoT, Proxy & AI** | `Modbus (TCP/UDP/RTU)` · `CoAP / CoAPS` · `SOCKS5` · `OpenAI` · `Serial` | RFC 7252 Observe/Blockwise, DTLS, proxy auth (GSSAPI), async streaming API |

---

## Supported Platforms & Toolchains

CI builds run on Linux, Windows and macOS. Test scope depends on the workflow trigger.

| Platform | Native I/O Backend | Toolchain | Status |
|---|---|---|---|
| **Linux** | `io_uring` / `epoll` | Clang 22 / 23 + `libc++` | Supported |
| **Windows** | `IOCP` (optional `RIO`) | Visual Studio 2026 (MSVC) | Supported |
| **macOS** | `kqueue` | Clang 21 + `libc++` | Supported |

---

## Quick Taste

### Compile-Time Typed Handlers: HTTP + Redis + MySQL XML + Background Jobs

Zero boilerplate, zero runtime reflection—path parameters, query options, injected services, and exception-isolated background coroutines are extracted directly from the C++23 handler signature:

```cpp
import std;
import cnetmod.coro;
import cnetmod.protocol.http.extractors;

namespace cn = cnetmod;
using namespace cnetmod::http;

// POST /posts/:id/like — reply 202 immediately, offload async events in background
app.post("/posts/:id/like", [](
    path<std::int64_t>     id,
    state<post_repository> posts,
    state<redis_board>     board,
    background             bg
) -> cn::task<json_response> {
    co_await posts->increment_like(*id);                         // MySQL XML mapper
    auto score = co_await board->zincrby("leaderboard", 1, *id); // Redis ZSET

    bg.dispatch([posts, post_id = *id]() -> cn::task<void> {     // Fire-and-forget, exception-isolated
        co_await posts->publish_like_event(post_id);
    });

    co_return json_response::accepted(
        std::format(R"({{"post_id":{},"likes":{}}})", *id, score));
});

// GET /leaderboard?top=10 — typed optional query + Redis top-N + MySQL batch hydration
app.get("/leaderboard", [](
    query<std::optional<int>, "top"> top,
    state<post_repository>           posts,
    state<redis_board>               board
) -> cn::task<json_response> {
    auto ids  = co_await board->top_ids("leaderboard", top->value_or(10));
    auto rows = co_await posts->find_by_ids(ids);                // XML <foreach> batch query
    co_return json_response::ok(serialize_leaderboard(rows));
});
```

### Entity ORM, Dynamic XML & Declarative Sharding

Pair the same async runtime with compile-time checked entity queries, MyBatis-style XML mappers, and zero-code-change sharding in `application.yml`:

```cpp
struct post_record {
    std::int64_t id{}, tenant_id{}, likes{}, version{};
    std::string  title;
    std::optional<cnetmod::orm::calendar_datetime> deleted_at;
};

CNETMOD_MODEL(post_record, "posts",
    CNETMOD_FIELD(id,         "id",         bigint,   PK | AUTO_INC),
    CNETMOD_FIELD(tenant_id,  "tenant_id",  bigint,   TENANT_ID),
    CNETMOD_FIELD(title,      "title",      varchar),
    CNETMOD_FIELD(likes,      "likes",      bigint),
    CNETMOD_FIELD(version,    "version",    bigint,   VERSION),
    CNETMOD_FIELD(deleted_at, "deleted_at", datetime, NULLABLE | LOGIC_DELETE))

// Compile-time type-checked query + pagination
cnetmod::orm::query_wrapper<post_record> q;
q.ge(&post_record::likes, std::int64_t{100}).order_by_desc(&post_record::likes);
auto page = co_await posts->page(q, /*page_no=*/1, /*page_size=*/20);
```

```xml
<!-- mapper/PostMapper.xml -->
<mapper namespace="PostMapper">
  <update id="incrementLike">
    UPDATE posts SET likes = likes + 1 WHERE id = #{post_id}
  </update>
  <select id="findByIds">
    SELECT id, title, likes FROM posts WHERE id IN
    <foreach collection="ids" item="id" open="(" close=")" separator=",">#{id}</foreach>
  </select>
</mapper>
```

```yaml
# application.yml — transparent database & table sharding
orm:
  sharding:
    enabled: true
    topologies:
      orders:
        logical_table: orders
        table_count: 64
        databases: [orders-0, orders-1]
        scatter_gather: false
        distributed_transactions: true
```

---

## Reproducible Benchmark Details

<details>
<summary><strong>View Cross-Language HTTP/1–3 Breakdown (i9-14900K, cnetmod vs Rust, Go, Java)</strong></summary>

<br>

Pinned 16-server-CPU / 16-client-CPU loopback comparison on Arch Linux/WSL2 (`oha 1.15.0`, 3-run mean, Clang 22.1.8, `io_uring`, `mimalloc`). Raw JSON and environment capture are archived under [`testing/bench/results/crosslang/2026-08-05-arch-go-java26`](testing/bench/results/crosslang/2026-08-05-arch-go-java26).

![Cross-language HTTP throughput comparison](docs/assets/crosslang-http-throughput-arch-2026-08-05.png)

| Protocol | **cnetmod** | Rust Baseline | Go | Java 26 (Jetty) |
|---|---:|---:|---:|---:|
| **HTTP/1.1** | **1.501M req/s** (P99 0.68ms) | 1.059M (`Hyper`) / 1.485M (`tokio-uring`) | 1.112M (`fasthttp`) / 510K (`net/http`) | 678K |
| **HTTPS/1.1** | **1.192M req/s** (P99 0.80ms) | 889K (`Hyper`) | 1.021M (`fasthttp`) / 587K (`net/http`) | 455K |
| **HTTP/2 (`h2c`)** | **1.354M req/s** (P99 0.39ms) | 1.142M (`monoio-h2`) / 104K (`Hyper`) | 240K (`net/http`) | 558K |
| **HTTPS/2** | **1.106M req/s** (P99 0.40ms) | 95K (`Hyper`) | 247K (`net/http`) | 379K |
| **HTTP/3 (QUIC)** | **259K req/s** (P99 1.59ms) | 185K (`Quinn/h3`) | 332 req/s (`quic-go`) | timeout |

</details>

<details>
<summary><strong>View Windows IOCP &amp; Protocol Guides</strong></summary>

<br>

| Benchmark (Windows VS 2026 MSVC 19.51 / IOCP) | Setup | Throughput |
|---|---|---:|
| HTTP/2 `h2c` (`crosslang_cnetmod_server` + `oha`) | 8w / 16w, `16×16` streams, 3-run mean | **1.76M / 1.77M req/s** (P99 **0.23 ms**) |
| HTTPS/2 (`crosslang_cnetmod_server` + `oha`) | 8w, `16×16` streams, 3-run mean | **1.40M req/s** (P99 **0.28 ms**) |
| HTTP/1.1 (`crosslang_cnetmod_server` + `oha`) | 8w / 16w, `256` conns, 3-run mean | **807.2K / 906.7K req/s** (P99 **0.70 ms**) |
| HTTPS/1.1 (`crosslang_cnetmod_server` + `oha`) | 8w, `256` conns, 3-run mean | **555.5K req/s** (P99 **0.73 ms**) |
| WebSocket echo (`bench_ws.exe 1000 16`) | 16w, 3-run mean / peak | **580.85K avg / 627.74K peak msg/s** |
| MQTT QoS0 broker burst (`bench_mqtt.exe 20000 8`) | 4w broker / 8 pub, 0 dropped | **385.37K avg / 388.63K peak msg/s** |
| gRPC / HTTP/3 (prior full matrix) | [`windows-http-grpc-2026-08-05.md`](testing/bench/results/windows-http-grpc-2026-08-05.md) | **220.8K / 77.6K req/s** |

- Raft guide: [docs/en/protocols/raft.md](docs/en/protocols/raft.md)
- Third-party dependency embedding guide: [docs/en/advanced/thirdparty-dependency-integration.md](docs/en/advanced/thirdparty-dependency-integration.md)
- AI coding-agent skill index: [skill/SKILL.md](skill/SKILL.md) · [llms.txt](llms.txt)

</details>

---

## Quick Start

### Build Requirements

**CMake 4.0+** is required for C++23 module support.

**Windows**: Latest Visual Studio 2026 with C++23 modules enabled.

**Linux**: Clang 22 / 23 with `libc++` and `liburing-dev` installed.
```bash
wget https://apt.llvm.org/llvm.sh && chmod +x llvm.sh
sudo ./llvm.sh 22 all
sudo apt install libc++-22-dev libc++abi-22-dev liburing-dev
```

**macOS**: Homebrew LLVM 21+ (system clang does not support C++23 modules).
```bash
brew install llvm ninja cmake
export PATH="/opt/homebrew/opt/llvm/bin:$PATH"  # Apple Silicon
export PATH="/usr/local/opt/llvm/bin:$PATH"      # Intel Mac
```

### Clone and Build

Protocols and auxiliary targets are opt-in—enable only what your application needs:

```bash
git clone --recursive https://github.com/banderzhm/cnetmod.git
cd cnetmod

# Lean SDK core
cmake -B build -DCNETMOD_DEPENDENCY_MODE=system
cmake --build build --target cnetmod_core

# Full validation build (all protocols, tests, examples, benchmarks)
cmake -B build-full -DCNETMOD_DEPENDENCY_MODE=system \
  -DCNETMOD_ENABLE_ALL_PROTOCOLS=ON \
  -DCNETMOD_BUILD_TESTS=ON -DCNETMOD_BUILD_EXAMPLES=ON
cmake --build build-full --target cnetmod_build_all
```

<details>
<summary><strong>Prebuilt SDKs, vcpkg &amp; Conan 2</strong></summary>

<br>

- **Prebuilt SDKs** — Select an archive matching your compiler, standard library and target platform from [GitHub Releases](https://github.com/banderzhm/cnetmod/releases). Check the ABI manifest against the [distribution guide](skill/infra/distribution.md).
- **vcpkg manifest (`vcpkg.json`)**:
  ```bash
  cmake -B build-vcpkg \
    -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" \
    -DCNETMOD_DEPENDENCY_MODE=vcpkg -DCNETMOD_BUILD_EXAMPLES=ON
  cmake --build build-vcpkg --target cnetmod_build_all
  ```
  On Windows with Visual Studio 2026, pass `-G"Visual Studio 18 2026" -DVCPKG_TARGET_TRIPLET=x64-windows-vs2026 -DVCPKG_OVERLAY_TRIPLETS=cmake/vcpkg-triplets`.
- **Conan 2**:
  ```bash
  conan install . --output-folder=build-conan --build=missing -s build_type=Release -s compiler.cppstd=23
  cmake --preset conan-default
  cmake --build --preset conan-release --target cnetmod_core
  ```
- **Manual `libc++` module paths** (if auto-detection fails on Linux/macOS):
  ```bash
  cmake -B build \
    -DLIBCXX_MODULE_DIRS=/usr/lib/llvm-22/share/libc++/v1 \
    -DLIBCXX_INCLUDE_DIRS=/usr/lib/llvm-22/include/c++/v1
  ```

</details>

---

## Architecture & Module Map

Pure C++23 module interfaces (`.cppm`) with platform-specific I/O implementations selected by CMake—no public header macro leakage and no third-party executor types crossing module boundaries:

| Layer | Modules |
|---|---|
| **Runtime & Coroutines** | `cnetmod.core` · `cnetmod.coro` · `cnetmod.io` · `cnetmod.executor` · `cnetmod.utils` |
| **Application & ORM** | `cnetmod.application` (YAML config, DI, OpenTelemetry, `task_supervisor`) · `cnetmod.orm` (Entity ORM, XML mappers, Sharding) |
| **Web & RPC** | `cnetmod.protocol.http` · `cnetmod.protocol.http.extractors` · `cnetmod.protocol.http.static_files` · `cnetmod.protocol.http.middleware.*` · `cnetmod.protocol.quic` · `cnetmod.protocol.websocket` · `cnetmod.protocol.grpc` |
| **Databases** | `cnetmod.protocol.postgresql` · `cnetmod.protocol.mysql` · `cnetmod.protocol.redis` · `cnetmod.protocol.mongodb` · `cnetmod.protocol.clickhouse` |
| **Messaging & Distributed** | `cnetmod.protocol.kafka` · `cnetmod.protocol.mqtt` · `cnetmod.protocol.amqp091` · `cnetmod.protocol.amqp10` · `cnetmod.protocol.raft` |
| **Transport, IoT & AI** | `cnetmod.protocol.tcp` · `cnetmod.protocol.udp` · `cnetmod.protocol.modbus` · `cnetmod.protocol.coap` · `cnetmod.protocol.socks5` · `cnetmod.protocol.openai` |

---

## How cnetmod Compares

Objective architectural overview against commonly evaluated C++ networking libraries:

| Capability | **cnetmod** | Boost.Asio / Beast | Drogon | Seastar | uWebSockets |
|---|---|---|---|---|---|
| **C++ Standard & Modules** | Pure **C++23 Modules** (`.cppm`) + native coroutines | Header-based C++11–20 | Header-based C++17/20 | C++20/23 futures/coroutines | Header-based C++17/20 |
| **Native I/O Backends** | `io_uring`, `IOCP` (`RIO`), `kqueue`, `epoll` | `epoll`, `IOCP`, `kqueue`, `io_uring` | `epoll`, `kqueue`, `IOCP` | Linux (`io_uring` / DPDK / `aio`) | `epoll`, `kqueue`, `libuv` (`io_uring` opt.) |
| **Cross-Platform CI** | Linux + Windows + macOS (Debug & Release) | Cross-platform | Cross-platform | Linux-focused | Cross-platform |
| **Web & RPC Protocols** | **HTTP/1.1, HTTP/2, HTTP/3 (QUIC), WebSocket, gRPC** | HTTP/1.1, WebSocket (via Beast) | HTTP/1.1, WebSocket | HTTP/1.1 | HTTP/1.1, HTTP/3 (opt.), WebSocket |
| **Built-in Data & Distributed Stack** | PostgreSQL, MySQL, Redis, MongoDB, ClickHouse, ORM/XML, Sharding, Kafka, MQTT, AMQP, **Raft** | Transport layer only | PostgreSQL, MySQL, SQLite, Redis, ORM | Custom storage/RPC apps | HTTP / WebSocket focused |

---

## Framework comparisons and guides

[Boost.Asio](https://banderzhm.github.io/cnetmod/vs/boost-asio/) · [Boost.Beast](https://banderzhm.github.io/cnetmod/vs/boost-beast/) · [Drogon](https://banderzhm.github.io/cnetmod/vs/drogon/) · [Seastar](https://banderzhm.github.io/cnetmod/vs/seastar/) · [HTTP/2](https://banderzhm.github.io/cnetmod/http2/) · [HTTP/3](https://banderzhm.github.io/cnetmod/http3/) · [API Gateway](https://banderzhm.github.io/cnetmod/api-gateway/) · [PostgreSQL](https://banderzhm.github.io/cnetmod/postgresql/) · [WebSocket](https://banderzhm.github.io/cnetmod/websocket/) · [gRPC](https://banderzhm.github.io/cnetmod/grpc/) · [MQTT](https://banderzhm.github.io/cnetmod/mqtt/) · [Redis](https://banderzhm.github.io/cnetmod/redis/) · [One million connections](https://banderzhm.github.io/cnetmod/million-connections/) · [AI coding](https://banderzhm.github.io/cnetmod/ai-development/)

## Frequently Asked Questions (FAQ)

### Can `cnetmod` replace Boost.Asio or Boost.Beast?

**Yes — and it goes far beyond them.** Boost.Asio and Beast carry two decades of C++03/11 header-only template and completion-token baggage while only covering raw transport, HTTP/1.1, and WebSocket. `cnetmod` is built from scratch with **zero legacy baggage** on pure C++23 Modules, native coroutines, and `std::expected`, delivering a **full-stack protocol suite** — HTTP/1.1, HTTP/2, HTTP/3 (QUIC), WebSocket, gRPC, PostgreSQL, MySQL, Redis, MongoDB, ClickHouse, Kafka, MQTT, AMQP, and Raft — on one unified `io_uring`/`IOCP`/`kqueue`/`epoll` runtime (ranked **#1 across all 7 protocol families** in HttpArena PR #2117). For new C++23 services it is a direct upgrade; existing Asio codebases can migrate service by service (see [http_demo.cpp](examples/http/http_demo.cpp)).

### What is `cnetmod` best suited for?

Production C++23 backend services requiring extreme throughput and low tail latency — including **AI gateways & LLM inference infrastructure** (with built-in AI/LLM communication protocols, low-latency SSE streaming, and **KV-cache-aware routing / prefix-cache dispatch**), high-throughput API gateways and reverse proxies, real-time WebSocket/gRPC services, IoT brokers (MQTT/Modbus/CoAP), and distributed consensus systems (Raft) — all on one unified runtime and full-stack protocol suite without stitching together incompatible libraries.

### Does `cnetmod` support Windows and macOS, or only Linux `io_uring`?

Linux uses `io_uring` or `epoll`, Windows uses `IOCP` (`RIO`), and macOS uses `kqueue` — all verified continuously on 3-platform CI. Measure the same workload on your target deployment platform before comparing backends.

### Do I need to compile every protocol if I only want HTTP or gRPC?

No. Protocols and auxiliary targets are opt-in in CMake, and prebuilt SDKs support component-level `find_package(cnetmod CONFIG REQUIRED COMPONENTS ...)` consumption.

### How can AI coding agents (Claude Code, Cursor, Codex, Antigravity) use `cnetmod` accurately?

Point your agent to [`llms.txt`](llms.txt) for a documentation index and [`skill/SKILL.md`](skill/SKILL.md) for verified module import rules, coroutine patterns, typed HTTP extractors, and ORM/sharding recipes.

---

## Documentation & Ecosystem

- **Guides**: [Getting Started](docs/en/getting-started.md) · [Architecture](docs/en/architecture.md) · [HTTP & Typed Extractors](docs/en/protocols/http.md) · [ORM & Sharding](docs/en/advanced/orm-guide.md) · [Raft](docs/en/protocols/raft.md)
- **AI Coding Agents**: [`skill/SKILL.md`](skill/SKILL.md) · [`llms.txt`](llms.txt) · [`CITATION.cff`](CITATION.cff)
- **App Starter Template**: [cnetBoot](https://github.com/banderzhm/cnetBoot)

## License

MIT. See [LICENSE](LICENSE) for details.
