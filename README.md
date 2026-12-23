# cnetmod

**cnetmod** is a high-performance, cross-platform **C++23 Modules** asynchronous networking engine and full-stack protocol library, built on native stackless coroutines and platform-native I/O backends (`io_uring`, `IOCP`, `kqueue`, `epoll`).

Designed for production services that demand both extreme throughput and modern C++ ergonomics, **cnetmod** unifies **HTTP/1.1, HTTP/2, HTTP/3 (QUIC), WebSocket, and gRPC** alongside native async drivers for **PostgreSQL, MySQL, Redis, MongoDB, ClickHouse, Kafka, MQTT, AMQP, and Raft** on a single shared-nothing runtime.

<p>
  <a href="https://github.com/banderzhm/cnetmod/actions/workflows/linux-clang.yml"><img src="https://img.shields.io/github/actions/workflow/status/banderzhm/cnetmod/linux-clang.yml?label=Linux" alt="Linux"></a>
  <a href="https://github.com/banderzhm/cnetmod/actions/workflows/macos-clang.yml"><img src="https://img.shields.io/github/actions/workflow/status/banderzhm/cnetmod/macos-clang.yml?label=macOS" alt="macOS"></a>
  <a href="https://github.com/banderzhm/cnetmod/actions/workflows/windows-msvc.yml"><img src="https://img.shields.io/github/actions/workflow/status/banderzhm/cnetmod/windows-msvc.yml?label=Windows" alt="Windows"></a>
  <a href="https://github.com/banderzhm/cnetmod/actions/workflows/develop.yml"><img src="https://img.shields.io/github/actions/workflow/status/banderzhm/cnetmod/develop.yml?branch=develop&label=Develop%20CI" alt="Develop CI"></a>
</p>

English | [简体中文](README_zh.md) | [llms.txt](llms.txt)

---

## Why cnetmod

- **Native C++23 Modules & Coroutines**: Built from the ground up with `import cnetmod.*;` and C++23 stackless coroutines—no legacy macro boilerplate, no callback pyramids, and clean structured concurrency.
- **Shared-Nothing Multi-Core Architecture**: Each worker runs an independent event loop bound to its CPU core over native `io_uring`, `IOCP`, `kqueue`, or `epoll`, eliminating cross-thread lock contention on the hot path.
- **One Runtime, Full Protocol Stack**: Build web services, API gateways, RPC backends, IoT brokers, and distributed services with one cohesive dependency instead of stitching together incompatible networking libraries.
- **Production-Ready Distribution**: Continuously verified in Debug and Release across Linux, Windows, and macOS, with versioned prebuilt SDKs (`find_package` + CMake components) and AI coding-agent documentation under [`skill/`](skill/).

---

## Benchmarks

Verified on [HttpArena](https://http-arena.com/compare/cpp/) (independent 128-thread bare-metal benchmark suite, AMD Ryzen Threadripper PRO 3995WX):

| Benchmark | Standing | Throughput |
|---|---|---|
| **C++ HTTP Engines** | **#1 C++ Engine** | Top-ranked in the C++ HTTP Engines league |
| **gRPC Unary TLS** | **#1 Overall** | **7.35M req/s** |
| **HTTP/2 (`h2c`)** | **Top Tier** | **14.0M req/s** |
| **HTTP/3 (QUIC)** | **Full Native H3** | **7.17M req/s** |
| **WebSocket Pipeline** | **Top Tier** | **62.9M msg/s** |
| **HTTP/1.1 (`baseline-4096`)** | **Top Tier** | **3.94M+ req/s** |

---

## Protocol Suite

| Domain | Protocols | Production Capabilities |
|---|---|---|
| **Web & RPC** | `HTTP/1.1` · `HTTP/2` · `HTTP/3 (QUIC)` · `WebTransport` · `WebSocket` · `gRPC` | TLS 1.3 (OpenSSL / BoringSSL), typed extractors, router & middleware, static files, Gzip / Brotli |
| **Databases & ORM** | `PostgreSQL` · `MySQL` · `Redis` · `MongoDB` · `ClickHouse` | Type-safe Entity ORM, MyBatis-style XML mappers, sharding, XA, RESP3 & Cluster |
| **Messaging & Streaming** | `Kafka` · `MQTT v3.1.1 / v5.0` · `AMQP 0-9-1` · `AMQP 1.0` | Broker & client, consumer groups, transactions, RabbitMQ & Artemis compatible |
| **Distributed Systems** | `Raft` | Leader election, log replication, snapshots, joint consensus, TLS / mTLS transport |
| **IoT, Proxy & AI** | `Modbus (TCP/UDP/RTU)` · `CoAP / CoAPS` · `SOCKS5` · `OpenAI` · `Serial` | RFC 7252 Observe/Blockwise, DTLS, proxy auth (GSSAPI), async streaming API |

---

## Supported Platforms & Toolchains

Every platform is continuously built and tested in both Debug and Release configurations, with prebuilt SDK packages available on GitHub Releases ([distribution guide](skill/infra/distribution.md)):

| Platform | Native I/O Backend | Toolchain | Status |
|---|---|---|---|
| **Linux** | `io_uring` / `epoll` | Clang 22 / 23 + `libc++` | Supported & Verified |
| **Windows** | `IOCP` (optional `RIO`) | Visual Studio 2026 (MSVC) | Supported & Verified |
| **macOS** | `kqueue` | Clang 22 + `libc++` | Supported & Verified |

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

## Additional Benchmarks

Beyond the independent [HttpArena](https://http-arena.com/compare/cpp/) suite above, reproducible local benchmarks (Intel Core i9-14900K, Release builds) cover cross-language HTTP/1–3, Raft consensus, Windows IOCP, and MQTT:

| Workload | Environment | Highlights | Reproducer |
|---|---|---|---|
| **Cross-Language HTTP/1–3** | Linux (`io_uring`, Clang 22, 16+16 CPUs) | **1.50M req/s** HTTP/1.1 (**+41.7%** vs Rust Hyper), **1.35M req/s** h2c, **259K req/s** HTTP/3 (**+39.7%** vs Quinn) | [`testing/bench/crosslang`](testing/bench/crosslang) |
| **Raft Consensus** | Release, single & 5-node cluster | **5.17M – 5.50M ops/s** single-node commit · **0.80M – 0.83M ops/s** 5-node majority | [`testing/bench/bench_raft.cpp`](testing/bench/bench_raft.cpp) |
| **Windows IOCP Stack** | Windows (VS 2026 MSVC, 16 workers) | **456.6K msg/s** WS · **338.7K req/s** H1 · **220.8K req/s** gRPC · **77.6K req/s** H3 (100% success) | [`windows-http-grpc-2026-08-05.md`](testing/bench/results/windows-http-grpc-2026-08-05.md) |
| **MQTT v5 Broker Burst** | Windows IOCP (4 workers, 8 publishers) | **128.2K msg/s** avg · **133.8K msg/s** peak (0 dropped) | `bench_mqtt` |

<details>
<summary><strong>View Cross-Language HTTP/1–3 Breakdown (cnetmod vs Rust, Go, Java)</strong></summary>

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

| Benchmark (Windows VS 2026 / IOCP, 16 workers) | Command | Throughput |
|---|---|---:|
| HTTP/1.1 cleartext | `bench_http.exe 1000 16 multicore` | **338.66K req/s** |
| HTTPS/1.1 | `bench_http.exe 1000 16 multicore` | **306.28K req/s** |
| HTTP/2 `h2c` / HTTPS/2 | `bench_http.exe 1000 16 multicore` | **255.04K / 235.49K req/s** |
| WebSocket / WSS echo | `bench_ws.exe 1000 16` | **456.59K / 400.70K msg/s** |
| gRPC unary (`h2c`) | `bench_grpc.exe 5000 16 multicore` | **220.84K req/s** |
| HTTP/3 (`256` conns × `2` streams) | `h3_benchmark --connections 256 --client-workers 16 --concurrency 2` | **77.59K req/s** (100% ok) |
| MQTT QoS0 broker burst | `bench_mqtt.exe 20000 8 clientburst multi` | **128.18K avg / 133.78K peak msg/s** |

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

**macOS**: Homebrew LLVM 22+ (system clang does not support C++23 modules).
```bash
brew install llvm ninja cmake
export PATH="/opt/homebrew/opt/llvm/bin:$PATH"  # Apple Silicon
export PATH="/usr/local/opt/llvm/bin:$PATH"      # Intel Mac
```

### Clone and Build

The repository supports three common build paths:

- **System CMake build** (`system`): native CMake using installed libraries and the pinned Git submodules under `3rdparty`.
- **vcpkg manifest build**: lets vcpkg own the dependencies; on Windows + VS 2026 use the included `x64-windows-vs2026` overlay triplet.
- **Conan build/package**: supports Conan-based distribution and reuse; `conan create` validates recipe export, isolated build, and packaging.

On push and pull requests, GitHub Actions builds `cnetmod_core` on Windows,
Linux, and macOS. Run a workflow manually for its full test and interoperability
gates; this keeps the everyday core build separate from the heavier test suite.

```bash
# Clone the repository
git clone https://github.com/banderzhm/cnetmod.git
cd cnetmod

# Initialize submodules (required for third-party dependencies)
git submodule update --init --recursive

# Build the lean SDK core (protocols and auxiliary targets are opt-in)
cmake -B build -DCNETMOD_DEPENDENCY_MODE=system
cmake --build build --target cnetmod_core

# Configure the framework maintainer's complete validation build explicitly
cmake -B build-full -DCNETMOD_DEPENDENCY_MODE=system \
  -DCNETMOD_ENABLE_ALL_PROTOCOLS=ON \
  -DCNETMOD_BUILD_TESTS=ON \
  -DCNETMOD_BUILD_EXAMPLES=ON \
  -DCNETMOD_BUILD_BENCH=ON
cmake --build build-full --target cnetmod_build_all

# Visual Studio generators with C++ modules: use single-node MSBuild
cmake --build build-full --target cnetmod_build_all --config Debug -- /m:1
```

### Build with vcpkg

The repository includes `vcpkg.json`, so a user with vcpkg can let manifest mode
install the supported third-party dependencies:

```bash
cmake -B build-vcpkg \
  -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" \
  -DCNETMOD_DEPENDENCY_MODE=vcpkg \
  -DCNETMOD_BUILD_EXAMPLES=ON
cmake --build build-vcpkg --target cnetmod_build_all
```

On Windows with multiple Visual Studio versions installed, force Visual Studio
2026 with the included overlay triplet:

```bat
set VCPKG_ROOT=<path-to-vcpkg>
set VCPKG_VISUAL_STUDIO_PATH=<path-to-Visual-Studio-2026>

:: Optional: move vcpkg caches off the C drive when space is limited.
set X_VCPKG_REGISTRIES_CACHE=%USERPROFILE%\.cache\vcpkg\registries
set VCPKG_DOWNLOADS=%USERPROFILE%\.cache\vcpkg\downloads

%VCPKG_ROOT%\vcpkg.exe install --triplet x64-windows-vs2026 ^
  --overlay-triplets=cmake\vcpkg-triplets

cmake -S . -B build-vcpkg-vs2026 -G"Visual Studio 18 2026" ^
  -DCMAKE_TOOLCHAIN_FILE=%VCPKG_ROOT%/scripts/buildsystems/vcpkg.cmake ^
  -DCNETMOD_DEPENDENCY_MODE=vcpkg ^
  -DVCPKG_TARGET_TRIPLET=x64-windows-vs2026 ^
  -DVCPKG_OVERLAY_TRIPLETS=cmake/vcpkg-triplets

cmake --build build-vcpkg-vs2026 --config Release --target cnetmod_build_all
```

Choose exactly one dependency mode per build directory. `system` checks locally
installed libraries and falls back to pinned submodules where available; on
Linux it prints Arch, Ubuntu, and CentOS installation commands for missing
optional libraries. `vcpkg` and `conan` require their
own toolchain and use package targets for managed dependencies. BoringSSL,
simdjson, and the YAML C++23 module facade remain pinned source dependencies in
all three modes. Use a fresh build directory when changing modes.

### Build with Conan

The repository also includes a Conan 2 recipe:

```bash
conan install . --output-folder=build-conan --build=missing \
  -s build_type=Release -s compiler.cppstd=23
cmake --preset conan-default
cmake --build --preset conan-release --target cnetmod_core
```

For Visual Studio 2026, use Conan 2.30+ and CMake 4.2+ so MSVC 195 and the
`Visual Studio 18 2026` generator are recognized:

```bat
:: Optional: move Conan cache and temp files off the C drive when space is limited.
set CONAN_HOME=%USERPROFILE%\.conan2-vs2026
set TEMP=%USERPROFILE%\.cache\build-tmp
set TMP=%USERPROFILE%\.cache\build-tmp

conan --version
conan install . --output-folder=build-conan-vs2026 --build=missing ^
  -s build_type=Release ^
  -s compiler=msvc -s compiler.version=195 ^
  -s compiler.runtime=dynamic -s compiler.runtime_type=Release ^
  -s compiler.cppstd=23 ^
  -c tools.cmake.cmaketoolchain:generator="Visual Studio 18 2026"

cmake --preset conan-default
cmake --build --preset conan-release --target cnetmod_core

:: Optional: validate recipe export, isolated build, and packaging
conan create . --build=missing -pr:h vs2026 -pr:b vs2026
```

The default Conan recipe installs the remaining ConanCenter packages such as
`pugixml`, `leveldb`, `openssl`, and `zlib`. JSON is provided through the
`cnetmod.json` compatibility interface. The runtime compiles the pinned
simdjson implementation and uses it for parsing.
`mimalloc` is enabled by default and can be disabled with
`-o cnetmod/*:with_mimalloc=False`. `stdexec` is normally taken from
`3rdparty/stdexec`; if your Conan remote provides the upstream `p2300` package,
enable `-o cnetmod/*:with_stdexec_package=True`.

The build system auto-detects standard library module paths for MSVC and libc++. On Windows, install the latest Visual Studio 2026 and use the default auto-detected MSVC module paths. If detection fails on Linux/macOS, manually specify:
```bash
# Linux/macOS with clang
cmake -B build \
  -DLIBCXX_MODULE_DIRS=/usr/lib/llvm-22/share/libc++/v1 \
  -DLIBCXX_INCLUDE_DIRS=/usr/lib/llvm-22/include/c++/v1
```

## Architecture

**Module structure**: Pure C++23 module interfaces (`.cppm`) with no headers. Platform-specific implementations in `.cpp` files selected via CMake.

```
cnetmod.core          — socket, buffer, address, error, log, dns, ssl, serial_port
cnetmod.coro          — task, spawn, channel, mutex, semaphore, timer, cancel
cnetmod.io            — io_context + platform backends (iocp, io_uring, epoll, kqueue)
cnetmod.executor      — async_op, server_context, coroutine scheduler, CPU-pool bridge
cnetmod.protocol.tcp  — TCP acceptor/connector
cnetmod.protocol.udp  — UDP async I/O
cnetmod.protocol.http — HTTP/1.1 + HTTP/2 + HTTP/3 client/server, router, middleware, and QPACK
cnetmod.protocol.http.extractors — C++23 compile-time typed extractors (path, query, header, state, background)
cnetmod.protocol.http.static_files — Lock-free per-worker static file server with precompression
cnetmod.protocol.quic — QUIC transport, TLS 1.3, connection migration, multipath, and congestion control
cnetmod.protocol.websocket — WebSocket server
cnetmod.protocol.socks5 — SOCKS5 proxy client + server
cnetmod.protocol.mqtt — MQTT broker + client (v3.1.1 / v5.0)
cnetmod.protocol.kafka — Kafka producer, consumer groups, offsets, idempotence, transactions
cnetmod.protocol.amqp091 — AMQP 0-9-1 / RabbitMQ client, channels, confirms, recovery
cnetmod.protocol.amqp10 — AMQP 1.0 client, sessions, links, flow control, settlement
cnetmod.protocol.mysql — MySQL async client + ORM
cnetmod.protocol.redis — Redis async client
cnetmod.protocol.raft — Raft replicated state machine, storage, transport, runtime, membership, snapshots
cnetmod.protocol.modbus — Modbus TCP/UDP/RTU client + server
cnetmod.protocol.coap — CoAP UDP client + server, datagram codec, resource router
cnetmod.protocol.openai — OpenAI API client
cnetmod.protocol.http.middleware.*  — HTTP middleware components
cnetmod.utils         — Protocol conversion utilities (endian, CRC, hex, register conversion)
```

**Scheduler/executor**: `io_context` provides `post(coroutine_handle<>)` for thread-safe task submission. Platform-specific `wake()` implementations:
- Windows: `PostQueuedCompletionStatus` with sentinel key
- Linux io_uring: Non-blocking pipe + io_uring read
- Linux epoll: eventfd drain trigger
- macOS kqueue: pipe drain trigger

**Coroutine primitives**: `task<T>` uses symmetric transfer for tail-call optimization. `spawn()` bridges eager coroutines to the scheduler via `detached_task`.

**Async operations**: RAII-based async_op base class with platform-specific overlap/submission tracking. Completion callbacks resume awaiting coroutines via `post()`.

## Design Rationale

**Why modules?** Zero-cost header-free build model. Reduced compile times and cleaner API surface. Aligns with C++23 standard library direction.

**Why coroutines?** Zero-overhead async/await without callback hell. Stackless coroutines compile to state machines with optimal performance.

**Why io_uring/IOCP/kqueue?** Platform-native async I/O delivers best performance. io_uring avoids syscall overhead. IOCP is battle-tested for Windows servers. kqueue is the only option for macOS.

**Why a private executor backend?** cnetmod exposes only its own coroutine APIs (`task`, `io_scheduler`, `task_group`, and `blocking_invoke`). The current CPU-pool implementation may use stdexec internally in ordinary `.cpp` files, but no sender/receiver or third-party executor type crosses a public module boundary.

## Project Status

cnetmod is a modern C++23 network library showcasing the power of modules and coroutines. It provides production-grade implementations of HTTP/1.1, HTTP/2, HTTP/3, MQTT, MySQL, WebSocket, Modbus, CoAP, and more, all built with zero-overhead async/await.

The library demonstrates that C++23 modules are ready for real-world use, with full cross-platform support on Linux, macOS, and Windows.

## License

MIT License. See LICENSE file for details.
