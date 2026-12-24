# HttpArena Gap Closure Execution Record

## Record rules

This file is append-only. It prevents benchmark work from being repeated,
mixed across machines, or attributed to the wrong source revision.

Each work session must record:

1. date and queue item;
2. cnetmod branch, commit, and worktree state before editing;
3. HttpArena commit and result snapshot;
4. hypothesis and the exact path being changed;
5. build identity, compiler, flags, allocator, worker count, affinity, kernel,
   and load-generator identity;
6. commands and output locations;
7. every baseline and candidate round;
8. focused tests and cross-profile gates;
9. retained, reverted, or inconclusive decision;
10. the one exact continuation point.

Do not combine results from different machines in one comparison. Do not call
a diagnostic harness an official run. Failed and rejected experiments remain
in this record, with their reason, so they are not repeated later.

## Current handoff

| Field | Value |
|---|---|
| Active item | H2 - Reduce HTTP/1 connection churn |
| cnetmod worktree | `E:\github\cnetmod-httparena-gap-closure` |
| cnetmod branch | `new/httparena-gap-closure` |
| Starting revision | `f60ac87fef42aa92217d1d537427bd400b8653f4` |
| Upstream base | `origin/develop` |
| HttpArena inspection worktree | `E:\github\HttpArena-cnetmod-current` |
| HttpArena branch | `update/cnetmod-current` |
| Result revision | `2802675ec` |
| Uncommitted cnetmod change | W1 eager multishot receive, W2 borrowed echo writes, W3 direct upgrade handoff, skill sync, and these performance records |
| Current code change | W1-W3 are retained; both H1 candidates tested so far were removed |
| Continuation point | Reprofile H1 on the benchmark host; local parser reset, immediate send, and provided-buffer borrowing candidates were all rejected |

## 2026-10-30 - Queue initialization

### Inputs inspected

- HttpArena result file: `site/data/results/cnetmod.json` at `2802675ec`.
- HttpArena scoring catalog: `scripts/gen_leaderboard_data.py`.
- cnetmod performance history:
  `docs/performance/httparena-2026-optimization-plan.md`.
- cnetmod HTTP, HTTP/3, and WebSocket project skills.
- Published cnetmod Gateway adapters and the leading Gateway and WebSocket
  adapters in the current HttpArena checkout.

### Baseline captured

The scored-row averages and absolute published leaders were copied into
`httparena-gap-closure.md`. The largest current profile gap is `gateway-h3`:
cnetmod averages 70,978 requests per second and the fastest published entry
averages 198,798, a 64.30% difference.

The current published cnetmod H3 Gateway uses Caddy as the HTTP/3 edge. Its
dynamic requests travel over loopback HTTP/1.1 to cnetmod. A previous local
experiment used a native edge, but it changed the measured stack and ran on
another host. It does not explain the published gap and is not the G1 path.

The cnetmod and vanilla Caddy configurations are equivalent except for their
backend port. Both use the same edge image, CPU split, HTTP/1.1 transport,
five-minute keepalive, and 2048 idle upstream connections. At 64 connections,
cnetmod records 81,481 requests per second with 343% backend CPU; vanilla
records 92,115 with 228% backend CPU. At 256 connections, cnetmod records
60,476 with 251% backend CPU; vanilla records 62,102 with 140% backend CPU.
The same-edge comparison supersedes the earlier native-edge direction.

### Decision

G1 is the only active item. No protocol hot-path source has been changed in
this branch. Keep Caddy unchanged and profile the ordinary cnetmod HTTP/1.1
backend before selecting a source change.

### Required G1 evidence

- adapter validation output;
- three matched cnetmod and vanilla `gateway-h3` rounds at 64 connections;
- three matched cnetmod and vanilla `gateway-h3` rounds at 256 connections;
- separate edge and backend CPU/memory;
- backend connections per worker, requests per connection, sends, and wakeups;
- response and error counts;
- `baseline`, `limited-conn`, `gateway-64`, and `production-stack` regression
  results;
- final retain or revert decision.

## 2026-10-30 - G1 direction correction

### Observation

The leading comparable adapters also use stock Caddy. Their higher scores show
that Caddy alone does not explain cnetmod's result. The same-edge CPU breakdown
shows more work in the cnetmod backend, especially at 64 connections.

### Decision

Do not replace Caddy. The native-edge adapter remains outside the active path.
G1 now profiles cnetmod behind the unchanged official edge and accepts only a
backend change supported by matched measurements.

### Exact continuation point

Run the unchanged official cnetmod and vanilla Gateway-H3 adapters serially on
the local Arch WSL environment. Capture three rounds at 64 and 256 connections,
then attach `perf` to cnetmod's backend during a separate 64-connection run.

## 2026-10-31 - G1 - same-edge local baseline and first candidate

### Source identity

- cnetmod revision: `613d053a1bdd6537dd9c6f35bf35fb9cede20cc6`
  for the adapter binary; the gap-closure worktree still starts at
  `f60ac87fef42aa92217d1d537427bd400b8653f4`.
- cnetmod worktree state: no framework source change; the plan and this record
  are untracked.
- HttpArena revision: `2802675ec6a52cb256fd4c6e47f2869e31ecfe04`.
- baseline binary SHA-256:
  `ef423a6666d275f5d006e1d165e32dc8ce697f64f5b2e15a6b0aacb5841853b7`.
- candidate binary SHA-256: not available because WSL stopped accepting new
  processes before the candidate build.

### Environment

- host allocation: 32 logical CPUs and 15 GiB WSL memory.
- OS and kernel: Arch Linux under WSL2,
  `6.18.54.1-microsoft-standard-WSL2`.
- compiler and standard library: Clang 23.1.4 with libc++.
- build: Release, ThinLTO, `x86-64-v3`, bundled mimalloc 3.5.3 and BoringSSL.
- local affinity: Caddy CPUs `0-7`, backend CPUs `8-15`, load generator CPUs
  `16-31`; H3 load-generator threads: 16.
- load generator: the HttpArena `h2load-h3:local` image at the revision above.
- duration and rounds: five seconds, three rounds, one profile at a time.

This machine is smaller than the official host. These numbers are paired local
diagnostics and are not official leaderboard results.

### Correctness results

The official Gateway-H3 validator completed 12 checks with 12 passes. It
covered HTTP/2 negotiation on the shared Caddy listener, static MIME and size,
404 handling, JSON shape and totals, database rows and empty ranges, and two
baseline query cases.

### Performance rounds

The table reports the harness parser's 2xx count divided by elapsed time. The
load generator's headline includes responses outside that exact interval and
is not used here.

| Variant | Connections | Round 1 | Round 2 | Round 3 | Median | Backend CPU | Backend memory | Errors |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| cnetmod | 64 | 23,463 | 25,263 | 22,958 | 23,463 | 120% / 152% / 111% | 211 / 214 / 221 MiB | 0 / 0 / 0 |
| vanilla-epoll diagnostic image | 64 | 24,811 | 28,374 | 27,473 | 27,473 | 71% / 80% / 71% | 54 / 58 / 57 MiB | 0 / 0 / 0 |
| cnetmod | 256 | 12,845 | 14,357 | 11,571 | invalid | 126% / 104% / 93% | 388 / 390 / 393 MiB | 1,282 / 1,095 / 4,108 HTTP 5xx |

The vanilla image came from the existing local October 20 build. It is not the
current adapter revision, so it is useful for locating the cost but cannot be
used as a release gate. Its 256-connection run was interrupted before a full
three-round result was captured.

### Diagnosis

Both adapters use stock Caddy with equivalent forwarding settings. The local
64-connection run again shows materially more backend CPU in cnetmod.

The Gateway workload sends seven fixed `/json` URIs, which account for 35% of
requests. The cnetmod adapter constructs a compression middleware with
`cache_capacity = 0`, so every request serializes the JSON and performs Brotli
compression. The framework already provides a bounded compression cache with
an application-defined semantic key. The vanilla adapter description and
source show that it reuses complete compressed JSON responses for this
low-cardinality workload.

### Candidate change

`E:\github\HttpArena-cnetmod-current\frameworks\cnetmod\server.cpp` now sets
the existing compression middleware's cache capacity to seven and keys entries
by the complete request URI. The middleware adds the negotiated content coding
to its internal key and compares the current source body before reuse. The
change does not bypass the handler, alter response bytes, or add a framework
API.

### Interruption

After the benchmark process was interrupted, WSL retained unresponsive client
processes. New `wsl` commands returned `-1`, and the current session lacks the
privilege needed to restart `WslService`. No candidate number is recorded.

### Decision

Keep Caddy unchanged. Keep the adapter candidate only as an uncommitted test
change until it compiles, passes validation, and improves the matched median.
Do not change the HTTP parser, router, or transport before this existing
framework capability is measured.

### Exact continuation point

After the Arch WSL runtime accepts processes again, rebuild only
`cnetmod-httparena`, create the same runtime image, rerun validation, then run
the 64-connection Gateway-H3 profile for three rounds with the affinity above.
If the median improves, run 256 connections after finding the source of its
HTTP 5xx responses; otherwise revert the adapter candidate.

## 2026-10-31 - G1 - explicit Gateway compression cache retained

### Source identity

- cnetmod adapter revision:
  `613d053a1bdd6537dd9c6f35bf35fb9cede20cc6`.
- cnetmod gap-closure worktree base:
  `f60ac87fef42aa92217d1d537427bd400b8653f4`.
- HttpArena revision:
  `2802675ec6a52cb256fd4c6e47f2869e31ecfe04`.
- baseline binary SHA-256:
  `ef423a6666d275f5d006e1d165e32dc8ce697f64f5b2e15a6b0aacb5841853b7`.
- final candidate binary SHA-256:
  `a3832dfb66441585a73a97d5e4276e33fea801a0c93111ac9a016af00407e2a1`.
- HttpArena worktree changes are uncommitted in `server.cpp`,
  `compose.gateway.yml`, and `compose.gateway-h3.yml`.

### Environment

- Arch Linux under WSL2, kernel `6.18.54.1-microsoft-standard-WSL2`.
- 32 logical CPUs and 15 GiB memory.
- Clang 23.1.4, libc++, Release, ThinLTO, `x86-64-v3`.
- bundled mimalloc 3.5.3 and BoringSSL.
- edge CPUs `0-7`, backend CPUs `8-15`, load-generator CPUs `16-31`.
- 16 load-generator threads, five-second rounds, one benchmark at a time.
- stock Nginx for Gateway-H2 and stock Caddy for Gateway-H3. Neither proxy
  configuration was changed.

These are paired local diagnostics. They are not leaderboard measurements.

### Hypothesis

The Gateway workload rotates across seven fixed JSON paths. The backend still
serialized every response, then ran Brotli again for every request. cnetmod
already has a bounded compression cache that executes the handler first,
compares the current source body, and reuses only the compressed bytes.

### Rejected intermediate forms

Enabling the cache for every `/json` request reduced CPU but lowered the
standalone persistent-connection JSON throughput. A request-time query check
also left cache selection on the common path. Both forms were rejected.

The retained form is explicit at startup. `server.cpp` keeps the original
compression options unless `CNETMOD_HTTP_STABLE_COMPRESSION_CACHE` is present.
Only the two Gateway compose files set this switch. The ordinary JSON,
HTTP/2 JSON, TLS JSON, and production-stack containers keep the original
middleware path without a request-time branch.

The cache capacity is seven and the semantic key is the request path. The
middleware still invokes JSON serialization on every request and compares the
new source body before reusing compressed bytes. This satisfies HttpArena's
live-serialization rule and does not create a pre-serialized response cache.

### Correctness results

- focused JSON validation: 5 passed, 0 failed;
- Gateway-H2 and Gateway-H3 validation: 24 passed, 0 failed;
- full isolated protocol and Gateway validation: 140 passed before the
  production-stack sidecar build;
- the first production-stack attempt stopped before startup because the
  Alpine package mirror refused the auth-sidecar build;
- rerunning production-stack with the already-built identical auth-sidecar
  image: 15 passed, 0 failed.

Combined code-path result: 155 checks passed and no application or protocol
check failed.

### Gateway-H2 performance

At 512 local connections the eight-CPU edge emitted many 5xx responses. The
official host assigns 40 logical CPUs to that edge, so the local 512 result is
invalid. The paired local gate therefore used 64 connections, where every
round completed without errors.

| Variant | Raw round 1 | Raw round 2 | Raw round 3 | Raw median | Harness best | Total CPU on winning round | Backend CPU | Peak memory | Errors |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| baseline | 94,156 | 104,922 | 101,736 | 101,736 | 103,678 | 1109.4% | 366% | 524 MiB | 0 / 0 / 0 |
| candidate | 103,118 | 107,845 | 103,412 | 103,412 | 106,990 | 987.8% | 243% | 434 MiB | 0 / 0 / 0 |

The raw median increased 1.65%; the harness result increased 3.19%. Total CPU
fell 10.96%, backend CPU fell 33.61%, and peak memory fell 17.18%.

### Gateway-H3 performance

The paired local gate used 64 connections. Every round completed without an
HTTP error, timeout, or lost QUIC packet.

| Variant | Raw round 1 | Raw round 2 | Raw round 3 | Raw median | Harness best | Median total CPU | Median backend CPU | Median memory | Errors |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| baseline | 32,398 | 35,665 | 36,625 | 35,665 | 32,095 | 820.4% | 134% | 479 MiB | 0 / 0 / 0 |
| candidate | 34,820 | 36,408 | 37,233 | 36,408 | 32,683 | 781.6% | 77% | 366 MiB | 0 / 0 / 0 |

The raw median increased 2.08%; the harness result increased 1.83%. Median
total CPU fell 4.73%, backend CPU fell 42.54%, and memory fell 23.59%.

### Standalone JSON regression gate

The retained configuration leaves the switch unset for the standalone image.
The official JSON validator passed all five checks. A three-round diagnostic
without connection retirement produced a median of 153,701 responses for the
baseline and 177,274 for the candidate. Local scheduling varied materially
between rounds, so this result is used only as a non-regression signal, not as
an improvement claim. The official `json-comp` run still belongs on the
benchmark host because this WSL instance exposes only 4,096 ephemeral ports
in its stable network configuration and cannot sustain the profile's
25-request connection retirement rate.

### Decision

Retain the adapter change. It uses an existing framework capability, is
explicitly enabled by the two Gateway stacks, leaves both edge proxies intact,
passes the complete local correctness matrix, and improves both Gateway
profiles while reducing backend CPU.

The local 256-connection H3 and 512-connection H2 trials are excluded: the
smaller host saturated the edge allocation and produced thousands of 5xx
responses in both variants. They do not show a candidate regression.

### Exact continuation point

Use the official benchmark host to run Gateway-H3 at 64/256 connections and
Gateway-H2 at 512/1024 connections from this retained adapter revision. Keep
the change only if those runs preserve the local CPU direction and complete
with zero errors. No additional local source change is needed before that
measurement.

## 2026-10-31 - W1 - eager shared multishot receive retained

### Source identity

- cnetmod worktree base:
  `f60ac87fef42aa92217d1d537427bd400b8653f4`.
- HttpArena revision:
  `2802675ec6a52cb256fd4c6e47f2869e31ecfe04`.
- baseline binary SHA-256:
  `1c3b226799c9b9f251d3e94525cd240c9d8328bfa8b06bbee3e95b069b7413c3`.
- retained candidate binary SHA-256:
  `32026e38ece26d9bd1ab447d20bddf0c58b801f1a759beec7a1fdaa983a6ca07`.

### Environment

- Arch Linux under WSL2, kernel `6.18.54.1-microsoft-standard-WSL2`.
- Clang 23.1.3, libc++, Release, ThinLTO, and `x86-64-v3`.
- bundled mimalloc 3.5.3 and BoringSSL.
- service CPUs `0-15`; load-generator CPUs `16-31`.
- 16 gcannon threads and 512 WebSocket connections.
- one benchmark process ran at a time.

These are paired local diagnostics. They are not leaderboard measurements.

### Profile evidence

With the original adaptive receive policy, pipeline depth one normally keeps
using one-shot receive submissions because a read rarely contains more than
one complete frame. The retained change starts the existing shared io_uring
multishot receiver when the synchronous message loop begins. TLS, non-io_uring,
cancellation, and unsupported-kernel paths retain their existing fallbacks.

At 16 workers, the matched ordinary-echo 20-second runs were:

| Variant | Throughput | p50 | p99 | p99.9 | Errors |
|---|---:|---:|---:|---:|---:|
| adaptive baseline | 422.42K/s | 1.05 ms | 3.85 ms | 8.36 ms | 0 |
| eager multishot | 424.44K/s | 1.05 ms | 3.74 ms | 7.86 ms | 0 |

Throughput increased 0.48%, p99 decreased 2.86%, and p99.9 decreased 5.98%.
The separate three-round five-second series produced medians of 418.38K/s
and 419.66K/s. Its warm-up round varied materially, so the longer matched
run is the primary ordinary-echo comparison.

Related 512-connection profile checks were:

| Variant | Pipeline 16 | Short-lived, 10 frames | Short-lived p99 | Read errors at shutdown |
|---|---:|---:|---:|---:|
| adaptive baseline | 6.60M/s | 199.18K/s | 6.71 ms | 19 |
| eager multishot | 6.65M/s | 203.33K/s | 5.85 ms | 21 |

Pipeline throughput increased 0.74%. Short-lived throughput increased 2.08%
and p99 decreased 12.82%. The load generator reported two additional read
errors while retiring about 102,000 connections; neither run reported connect
or timeout errors. This counter remains a required check in the official
three-round gate.

### Worker-count diagnostic

The unchanged adaptive binary produced 396.73K/s with four workers, 436.82K/s
with eight workers, and 422.42K/s with sixteen workers. Eight workers also
reduced p99 from 3.85 ms to 2.57 ms compared with sixteen workers. This WSL
host exposes sixteen service-side logical CPUs. The result does not justify a
global worker-default change because the same runtime serves every HTTP,
HTTP/2, gRPC, database, and WebSocket profile.

### Profiling

At eight workers, 20 seconds of symbolized `perf` sampling captured 18,350
samples with none lost. Kernel work dominated: `_raw_spin_unlock_irqrestore`
was 12.33%, `handle_softirqs` was 5.32%, and
`__pv_queued_spin_lock_slowpath` was 4.04%. The top cnetmod function was the
WebSocket parse-and-dispatch lambda at 0.68%. The WSL virtual network therefore
limits how much a user-space-only change can demonstrate on this host.

### Rejected candidate

Replacing the small unmasked frame path's two `push_back` calls and `insert`
with one `resize` and `memcpy` looked simpler, but two 20-second runs reached
430.18K/s and 431.72K/s at the otherwise faster eight-worker setting. The
original implementation reached 434.40K/s in the long profiling run and
436.82K/s in the ten-second worker curve. The rewrite was removed completely.

### Correctness and build results

- the candidate adapter compiled in Release mode with Clang 23.1.3;
- focused `test_websocket_frame`: 1 passed, 0 failed;
- ordinary, pipelined, and short-lived end-to-end echo loads all completed;
- no source change was made to frame parsing, masking, control-frame handling,
  TLS behavior, or fallback receive paths.

### Decision

Retain the eager start of the existing shared multishot receiver. It removes
one-shot receive resubmission from ordinary long-lived WebSocket connections,
passes the focused protocol test, improves all three local WebSocket profiles,
and leaves unsupported transports on their prior path.

### Exact continuation point

W2 starts from this candidate. Profile vectored response writes and borrowed
payload lifetime before changing frame storage. The official benchmark host
must repeat all three connection matrices and verify the short-lived read-error
counter before integration.

## 2026-10-31 - W2 - borrowed contiguous WebSocket echoes retained

### Source identity

- cnetmod worktree base:
  `f60ac87fef42aa92217d1d537427bd400b8653f4`.
- HttpArena revision:
  `2802675ec6a52cb256fd4c6e47f2869e31ecfe04`.
- W1 baseline binary SHA-256:
  `73e82dfbb700c304c6ce20c2df2f737fb6dc05bca1eedcda3474d24ec5f576c4`.
- W2 candidate binary SHA-256:
  `cc8fcb72022c2f696785e62bf8bca56a39354ea233d8d8387d4e4b39a9323fb5`.

### Environment

- Arch Linux under WSL2 with 32 logical CPUs.
- Clang 23.1.3, libc++, Release, bundled mimalloc, and mold.
- service CPUs `0-15`; load-generator CPUs `16-31`.
- eight cnetmod workers; 16 gcannon threads; 512 connections.
- one load process ran at a time.

### Change

The parser already validates the incoming client frame and unmasks its payload
in place. A masked client header is four bytes larger than the corresponding
server header. The synchronous echo path now writes the server header into that
available prefix and borrows one contiguous span through completion of the
socket write. A receive burst submits one span per response through
`async_write_gather_all`.

The borrowed path is limited to exact, unfragmented handler input on a
cleartext server connection without a cancellation token. A handler that
changes the payload, TLS, fragmented messages, ping, close, errors, and
cancellable writes keep the previous owning buffer. An io_uring provided
buffer is returned to its ring only after the borrowed write completes.

### Correctness

- Clang 23.1.3 Release adapter build completed.
- focused `test_websocket_frame`: 1 passed, 0 failed.
- the focused test now sends two masked frames in one write and receives both
  echoes through the synchronous message loop.
- ordinary and pipelined runs reported zero connect, read, and timeout errors.
- the generated `AGENTS.md` check and `git diff --check` passed.

### Performance

Three ten-second rounds produced these paired medians:

| Profile | W1 median | W2 median | Change |
|---|---:|---:|---:|
| ordinary echo | 433.29K/s | 461.00K/s | +6.4% |
| pipeline 16 | 6.98M/s | 7.21M/s | +3.3% |
| ten-frame connections | 204.75K/s | 205.04K/s | +0.1% |

Ordinary candidate rounds were 456.14K/s, 461.75K/s, and 461.00K/s.
Pipeline candidate rounds were 7.24M/s, 7.16M/s, and 7.21M/s. The short-lived
read-error counter remained small but noisy: the median was 18 for W1 and 24
for W2 while each round retired roughly 200,000 connections. Neither variant
reported connect or timeout errors. The official host must check that counter
again before integration.

### Decision

Retain W2. It removes the payload copy from the normal echo path, reduces a
pipeline burst to one buffer per response, preserves the fallback behavior,
and improves both scored long-lived profiles without reducing short-lived
throughput.

### Exact continuation point

W3 starts from this candidate and targets upgrade plus connection retirement.
The first profile should separate handshake parsing, accept-key generation,
socket close, and reconnect submissions before changing code.

## 2026-10-31 - W3 - direct HTTP upgrade handoff retained

### Profile

A 20-second ten-frame connection run captured 66,139 samples with none lost.
The WSL network kernel accounted for 71.55% of samples. Kernel spin and wakeup
paths led the report. In user space, mimalloc allocation and release routines
formed the largest cluster; WebSocket accept-key work did not lead the sample.

Code inspection then found two type-erased callbacks in one upgrade. The route
stored `connection_upgrade_handler_with_headers`. Later,
`take_connection_upgrade()` moved that callback and the header snapshot into a
second lambda, then stored the lambda in another `std::function`.

### Change

`request_context` now returns one internal `connection_upgrade_state`. It owns
the existing callback and header snapshot without another wrapper. The HTTP
server invokes the callback with the stored snapshot after writing the 101
response. Both public `upgrade_connection` overloads keep the same signatures.

### Correctness

- Clang 23.1.3 Release adapter build completed.
- `test_http_router`: passed.
- `test_websocket_frame`: passed, including handshake plus first-frame transfer
  and the two-frame pipeline case.
- ordinary and pipeline smoke runs completed with zero errors.

### Performance

The W2 ten-frame rounds were 204.38K/s, 205.04K/s, and 209.53K/s. W3 reached
210.36K/s, 210.84K/s, and 210.22K/s. The median increased from 205.04K/s to
210.36K/s, or 2.6%. A ten-second ordinary run reached 460.14K/s and pipeline
16 reached 7.32M/s, so the other two WebSocket profiles retained W2 performance.
The final binary SHA-256 was
`6473015122b405ab64ec225da90e64a85fac5db3c098bdf33b9c1095dda91e4f`.

### Decision

Retain W3. It removes one allocation from every protocol upgrade without
changing the public API, improves the connection-retirement profile, and does
not reduce the long-lived profiles.

### Exact continuation point

H1 follows W3. Start with the fixed HTTP/1 response path and preserve all W1,
W2, W3, and Gateway checks in the cross-profile gate.

## 2026-10-31 - H1 - parser reset and immediate send rejected

### Environment

- Arch Linux under WSL2 with 32 logical CPUs;
- Clang 23.1.3, libc++, Release, ThinLTO, and `x86-64-v3`;
- bundled mimalloc;
- HTTP service CPUs `0-15`, eight workers; gcannon CPUs `16-31`, 16 threads;
- 4,096 persistent connections, pipeline depth one, ten-second rounds;
- one load process ran at a time.

The WSL ephemeral port range was expanded from its local 4,096-port value
before measurement. A run that reported 82,377 connection failures was
discarded. Later, an unrelated Nexus test temporarily left loopback connects
in `SYN-SENT`; all zero-throughput attempts from that interval were also
discarded.

### Parser reset experiment

The first candidate tracked which of the 18 common request-header slots were
used and cleared only those slots during parser reset. The existing
`bench_http_parser` executable ran seven alternating rounds on CPU 0.

The reused-parser medians were 438.58 ns/op for the existing array fill and
438.94 ns/op for sparse clearing. The candidate was 0.08% slower. Its mask
updates and bit walk cost as much as the avoided stores, so the code and its
temporary regression test were removed.

### Immediate send experiment

The second candidate sent each cleartext HTTP/1 response through
`async_write_gather_all`. On Linux that function attempts non-blocking
`sendmsg` before falling back to the asynchronous write loop. This approach
improved WebSocket echo because one receive burst can carry several response
frames. H1 normally has one outstanding request per connection, so it does
not obtain that batching benefit.

| Variant | Round 1 | Round 2 | Round 3 | Median | HTTP errors |
|---|---:|---:|---:|---:|---:|
| existing one-SQE io_uring write | 414.89K/s | 415.52K/s | 392.83K/s | 414.89K/s | 0 |
| synchronous sendmsg then fallback | 425.68K/s | 374.00K/s | 273.98K/s | 374.00K/s | 0 |

The candidate median was 9.9% lower and became less stable as socket pressure
increased. It was removed. H1 keeps the existing single io_uring SEND and its
partial-write continuation.

### Correctness

- Clang 23.1.3 Release adapter build completed for both candidates;
- `test_http_parser`, `test_http_response`, and `test_http_router` passed;
- all retained benchmark rounds returned only 2xx responses;
- no parser or HTTP send candidate remains in the worktree.

### Exact continuation point

Do not retry sparse slot clearing or a synchronous send before the H1 async
write unless a later batching design changes the one-response-per-read shape.

### Provided-buffer borrowing experiment

A third candidate let a complete request borrow the io_uring provided buffer
through handler execution. Fragmented input converted to parser-owned storage
before the next receive. Pipeline bytes stayed in the same provided block.
The parser, response, router, and WebSocket upgrade tests all passed.

Holding each block through the response write reduced the first valid round to
387.52K/s. Releasing a fully consumed block immediately before SEND recovered
406.76K/s and 405.55K/s. Valid paired baseline rounds ranged from 408.53K/s to
415.52K/s. The small copy was cheaper than the extra lifetime state and buffer
ring pressure, so the parser and server changes were removed completely.

### Final H1 local decision

All three H1 candidates were rejected and the original parser plus one-SQE
response write were restored. The local profile spends most samples in the
WSL network kernel, and the eight-worker run outperformed the sixteen-worker
run. No global worker default changed because the official host has a
different CPU topology and also runs HTTP/2, HTTP/3, gRPC, database, and
Gateway profiles.

### Exact continuation point

Reprofile the unchanged H1 path on the benchmark host with eight physical
cores versus eight SMT pairs before selecting another source change. Preserve
the current parser copy and one-SQE SEND until that comparison identifies a
userspace cost above local noise.

## 2026-11-01 - H1/H2 - parser allocation and connection sharding rejected

### Source identity

- cnetmod worktree base:
  `f60ac87fef42aa92217d1d537427bd400b8653f4`;
- parser baseline binary SHA-256:
  `4b21f796e1884a0802a33e44804dd8d78be4f9d44300ef0728673b407c6d950c`;
- parser candidate binary SHA-256:
  `8088e49010dd82eea217eb9ffe9aedbb8406c0f55bb44c362258b5330c1ccb16`;
- sharded lifecycle candidate binary SHA-256:
  `d3850f59d0c2d1cc2360020d4c80b7580db780f20601a8fca3c246cec246833e`.

### Environment

- Arch Linux under WSL2, kernel 6.18.54.1;
- Clang 23.1.3, libc++, Release `-O3 -DNDEBUG`, mold, bundled mimalloc;
- gcannon 0.6.1, one load process at a time;
- parser A/B used eight workers and 512 connections;
- lifecycle A/B used sixteen workers, 512 connections, and ten requests per
  connection.

### Lazy extension-header index

The candidate removed the eager `unordered_map::reserve(32)` from every
request parser. Common request headers use fixed slots, so the extension map
normally remains empty. Seven matched parser rounds gave these medians:

| Variant | Complete request | Common fixed headers | Fragmented at byte 31 |
|---|---:|---:|---:|
| eager reserve | 441.37 ns | 110.12 ns | 934.97 ns |
| lazy allocation | 443.90 ns | 107.86 ns | 940.79 ns |

The targeted common-header case improved 2.05%. Complete and fragmented cases
moved by less than the 1% local noise gate. End-to-end checks did not carry the
microbenchmark gain:

| Variant | Persistent rounds | Median | Short-lived rounds | Median |
|---|---|---:|---|---:|
| eager reserve | 441.09 / 457.29 / 458.12 K/s | 457.29 K/s | 200.13 / 197.33 / 195.60 K/s | 197.33 K/s |
| lazy allocation | 456.54 / 450.19 / 453.56 K/s | 453.56 K/s | 197.38 / 197.33 / 196.53 K/s | 197.33 K/s |

The persistent median moved down 0.82%, while the short-lived median was
identical. The source change and temporary benchmark case were removed.

### io_uring submission threshold

The unchanged server ran three rotated rounds with submission thresholds 8,
16, and 32. Medians were 456.08K/s, 458.06K/s, and 456.97K/s respectively.
The existing threshold of 16 remained fastest and no configuration changed.

### Connection lifecycle sharding

The H2 candidate replaced the server-wide connection-registration latch with
one latch per event loop. It also used a per-loop active counter when no
connection limit was configured. A configured connection limit retained the
single atomic counter, so admission remained strict. `abort_connections()`
set one terminal flag and then visited every shard under its own latch.

At eight workers, sharding the registration list alone moved the short-lived
median from 219.41K/s to 219.59K/s. The 0.08% difference was below noise. The
complete candidate then ran three alternating rounds at sixteen workers:

| Variant | Round 1 | Round 2 | Round 3 | Median | Median p99 |
|---|---:|---:|---:|---:|---:|
| global latch and counter | 189.76K/s | 175.48K/s | 202.47K/s | 189.76K/s | 7.09 ms |
| per-loop latch and counter | 191.46K/s | 171.95K/s | 202.18K/s | 191.46K/s | 7.21 ms |

Throughput increased 0.90%, which did not pass the required 1% gate. Median
p99 also moved upward by 1.69%. The registry and counter changes were removed
completely.

### WSL high-connection exclusion

Runs with 4,096 connections and only eight local workers depleted or stalled
the local receive path after pressure. The listener remained visible while
new loopback connects stopped advancing. Each worker owns a shared ring with
256 receive blocks, whereas that local matrix assigned 512 connections to a
worker. The official benchmark uses many more server workers. Every zero-RPS
run and the partial 641-RPS run from this mismatched topology was excluded.

### Correctness

- the candidate built with Clang 23.1.3 in Release mode;
- `test_http_parser`, `test_http_response`, `test_http_router`,
  `test_http2_stream`, and `test_websocket_frame` passed before pressure;
- every retained load round returned only 2xx responses;
- no parser, submission-threshold, registry, counter, or temporary benchmark
  change remains in the worktree.

### Decision

H1 is closed locally without another retained source change. H2 remains active,
but the global registration latch and unlimited-mode connection counter must
not be revisited without a benchmark host that demonstrates a gain above 1%.

### Exact continuation point

Profile H2 accept, initial protocol detection, multishot-receive startup, and
connection retirement on a topology where receive-ring capacity exceeds the
connection count per worker. Preserve the current global registration list
until that profile identifies a larger lifecycle cost.

## 2026-11-01 - H2 - receive lifecycle closure

### Source identity

- cnetmod revision: `f60ac87fef42aa92217d1d537427bd400b8653f4`
- cnetmod worktree: `new/httparena-gap-closure`
- compiler: Clang 23.1.3 with libc++, Release, x86-64-v3, ThinLTO,
  mimalloc, and mold

### Experiments

The first candidate carried one multishot receive object from protocol
detection into HTTP/1 instead of creating a second receiver. It removed a
lifecycle boundary, but persistent throughput fell by about 1.8%. The source
change was removed.

The second candidate collapsed multishot cancellation into one suspension.
Both binaries came from the same configured build and differed only in that
change. The strict ten-request connection profile produced these rounds:

| Variant | Round 1 | Round 2 | Round 3 | Median |
|---|---:|---:|---:|---:|
| existing cancellation | 197.07K/s | 188.02K/s | 196.63K/s | 196.63K/s |
| single suspension | 189.34K/s | 192.82K/s | 190.16K/s | 190.16K/s |

The candidate regressed the median by 3.29%. It was removed completely.
`test_http_parser`, `test_http_response`, `test_http_router`,
`test_http2_stream`, and `test_websocket_frame` passed in the Release build.
HTTP/1 and h2c smoke requests also returned the expected body.

### Decision

H2 is closed without another retained change. The earlier WebSocket upgrade
handoff remains; neither receive ownership nor cancellation was changed.

## 2026-11-01 - H3 - delayed-request timer closure

### Environment

- server and load generator ran inside Arch Linux on WSL2;
- the same HttpArena adapter binary selected baseline or candidate through a
  temporary diagnostic switch;
- server workers used CPUs 0-7 and gcannon used CPUs 8-15;
- the matched diagnostic used 1,024 held connections, eight generator threads,
  a ten-second run, and the official `/delay/10` request template;
- every retained round completed without connect, read, or timeout errors.

An attempted 8,192-connection run exceeded the local eight-worker accept and
receive capacity. It returned only connection errors and was excluded before
any comparison was made.

### Timer aggregation experiments

A 250us deadline bucket added visible closed-loop delay. The first matched
round moved from 98.70K/s to 97.46K/s, so the remaining rounds were stopped.
A 10us bucket reduced that delay but still moved the median from 98.80K/s to
98.65K/s, a 0.15% regression.

The next candidate kept exact deadlines. Each event loop held one active
kernel timeout and a user-space minimum heap of sleepers. Its rounds were:

| Variant | Round 1 | Round 2 | Round 3 | Median |
|---|---:|---:|---:|---:|
| dedicated io_uring timeout | 99.02K/s | 98.82K/s | 98.94K/s | 98.94K/s |
| exact shared queue | 98.65K/s | 98.54K/s | 98.85K/s | 98.65K/s |

The heap and timeout-preemption work cost 0.28% at the median. The complete
queue implementation was removed.

### Coroutine-frame experiment

The final candidate let `async_sleep()` await an io_uring timeout directly,
removing the intermediate `async_timer_wait()` task frame without changing
the requested duration or kernel operation. Its matched rounds were:

| Variant | Round 1 | Round 2 | Round 3 | Median |
|---|---:|---:|---:|---:|
| existing sleep path | 99.04K/s | 99.15K/s | 98.71K/s | 99.04K/s |
| direct awaitable | 98.91K/s | 98.93K/s | 98.89K/s | 98.91K/s |

The 0.13% movement did not pass the one-percent retention gate. The awaitable,
diagnostic switch, added test, and local benchmark script were removed.

### Decision

H3 is closed without a retained timer change. Native per-request io_uring
timeouts remain faster than all three user-space aggregation designs on the
available machine. The worktree contains none of the rejected code.

## 2026-11-01 - T1 - TLS small-response write closure

### Environment

- server and load generator ran inside Arch Linux on WSL2;
- Clang 23.1.3, libc++, Release, x86-64-v3, ThinLTO, mimalloc, and mold;
- server workers used CPUs 0-7 and the load generator used CPUs 8-15;
- `h2load` 1.68.0 and `wrk` 4.2.0 were built from their upstream sources;
- every measured run had a two-second warm-up and returned without request
  errors.

### HTTP/2 batch-age experiment

The existing TLS HTTP/2 path already places small HEADERS and DATA frames in
one outbound buffer. Reducing its maximum batch age from 250us to 50us
produced the following matched rounds at 256 connections:

| Variant | Round 1 | Round 2 | Round 3 | Median |
|---|---:|---:|---:|---:|
| 250us | 6.321M/s | 6.372M/s | 6.227M/s | 6.321M/s |
| 50us | 6.334M/s | 6.373M/s | 6.325M/s | 6.334M/s |

The 0.21% median movement did not pass the one-percent retention gate. The
250us value was restored.

### TLS BIO direct-send experiments

The queue BIO sends ciphertext records of at least 8KiB directly and queues
smaller records for the asynchronous socket flush. Two opposite thresholds
were tested with the official JSON-TLS rotation script at 4,096 connections:

| Threshold | Baseline median | Candidate median | Change |
|---|---:|---:|---:|
| 64KiB | 214.25K/s | 212.46K/s | -0.83% |
| 4KiB | 219.30K/s | 213.42K/s | -2.68% |

Both candidates were removed. The existing 8KiB threshold balances the
ciphertext copy and asynchronous submission costs better on this path.

### Decision

T1 is closed without another retained source change. The existing HTTP/1.1
TLS path already emits a small response through one SSL write and one socket
submission. The HTTP/2 path already combines small response frames before its
TLS writer. T2 is now active.

## 2026-11-01 - T2 - HTTP/2 static copy boundary

### Source identity

- cnetmod worktree: `new/httparena-gap-closure`;
- compiler: Clang 23.1.3 with libc++, Release, x86-64-v3, ThinLTO,
  mimalloc, and mold;
- server workers used CPUs 0-7 and load generators used CPUs 8-15.

### Retained change

The static-file path already caches immutable bodies and self-contained HPACK
blocks. Its remaining per-response split came from the 4KiB borrowed-body
boundary. A borrowed response makes the TLS gather writer seal frame metadata
and the body with separate SSL writes. Copying a small body into the connection
batch costs one memory copy but removes that split.

Raising the boundary to 16KiB produced these official static-H2 rotations at
256 connections after a two-second warm-up:

| Variant | Round 1 | Round 2 | Round 3 | Median |
|---|---:|---:|---:|---:|
| 4KiB | 355.07K/s | 349.76K/s | 350.55K/s | 350.55K/s |
| 16KiB | 365.17K/s | 368.34K/s | 362.91K/s | 365.17K/s |

The median improved 4.17%. The candidate returned the same twenty resources
and retained disk revalidation, range handling, flow control, and END_STREAM
behavior.

### Cross-profile gate

| Profile | Baseline median | Candidate median | Change |
|---|---:|---:|---:|
| baseline-H2 | 6.181M/s | 6.317M/s | +2.21% |
| JSON-H2C | 1.064M/s | 1.076M/s | +1.14% |

The 32KiB boundary reduced the median by 0.56% relative to 16KiB and was
removed. Storing one body owner per queued response instead of one per
borrowed frame reduced the median by 0.87% and was also removed.

### Correctness

The HTTP/2 wire-image test now covers both sides of the retained boundary: a
20KiB body emits one borrowed 16KiB DATA payload and a copied 4KiB remainder;
a 1KiB body remains copied. The gather and copied paths still produce
identical bytes. Release tests `test_http2_stream`, `test_http_response`,
`test_http_parser`, and `test_http_router` passed 4/4.

### Decision

Retain the 16KiB boundary and close T2. No rejected threshold, ownership, or
temporary benchmark-script change remains in the worktree. Q1 is active.

## 2026-11-03 - Q1 - reuse inline HTTP/3 request-header storage

### Source identity

- cnetmod worktree: `new/httparena-gap-closure`;
- baseline revision: `2f1ff804`;
- baseline binary SHA-256:
  `1d863e6179a1ca35f024148c4443b273f82090a3e1e7be7fec888ecbdbfcfd50`;
- candidate revision: uncommitted Q1 candidate based on `2f1ff804`;
- HttpArena load generator: nghttp2 `h2load` 1.69.0 with HTTP/3.

### Environment

- Arch Linux on WSL2;
- Clang 23.1.3, libc++, C++23, Release `-O3`, frame pointers, mimalloc;
- server: CPUs 0-15, 16 workers;
- load generator: CPUs 16-31, 64 threads, 64 connections, 64 streams;
- request: `/baseline2?a=1&b=1` over HTTP/3;
- each run used a two-second warm-up and a five-second measurement window.

### Profile finding

The frame-pointer profile placed a repeated allocation under
`flat_map::insert_or_assign()` while QPACK decoded ordinary request headers.
The synchronous inline HTTP/3 handler completed before another inline request
could run on the same session, but its `header_map` vector was destroyed after
every request.

The retained change moves the two request maps into session-local scratch
storage after the handler returns. The next inline parse moves that storage
into the new request and clears its elements while preserving vector capacity.
Coroutine handlers and incomplete requests keep their existing owning paths.

### Rejected candidates

Three smaller QUIC layout candidates were implemented, tested, measured, and
then removed:

- a second inline retransmittable-frame slot reduced the six-run throughput
  median by about 5.0% and increased CPU/request by about 13.8%;
- cache-contiguous retired-stream slot indexing improved its first sample but
  the combined twelve-run median fell about 5.5%, while CPU/request rose about
  5.6%;
- removing the retired-stream slot's explicit used flag reduced its storage
  from about 32KiB to 24KiB per active connection, but combined throughput
  fell about 3.1% and CPU/request rose about 8.2%.

No source from these rejected candidates remains.

### Performance rounds

Two interleaved six-run rotations produced six measurements for each binary.
All twelve runs completed with zero failed requests.

| Variant | RPS rounds (millions) | Combined median | CPU seconds/request median | Change |
|---|---|---:|---:|---:|
| baseline | 5.112 / 6.079 / 6.062 / 5.783 / 5.302 / 5.950 | 5.867M/s | 1.791us | - |
| reused header storage | 4.588 / 6.261 / 6.141 / 5.290 / 5.784 / 6.105 | 5.944M/s | 1.756us | +1.32% RPS, -1.95% CPU/request |

The individual WSL runs were noisy, including one low sample for each side.
The combined median and CPU/request moved in the same favorable direction, so
the candidate passed the local retention gate.

### Correctness

- `test_http3_qpack`: 23/23 passed;
- `test_http3_frame`: 31/31 passed;
- complete QUIC/HTTP3 CTest selection: 41/41 passed after all fixture targets
  were built;
- complete configured Release suite: 100/100 passed;
- the official-parameter load runs returned zero failed requests.

### Decision

Retain session-local request-header and trailer capacity reuse. Q1 remains the
active queue item because this local improvement does not by itself close the
published baseline-H3 gap.

## 2026-11-03 - Q1 - reject value parameters and split owned STREAM headers

### Source identity

- cnetmod revision: `3bfa8df06840e0aab7cdd6221026f87fbd0a63b4`;
- cnetmod worktree: `new/httparena-gap-closure`;
- compiler: Clang 23.1.3, libc++, Release, ThinLTO, mimalloc;
- server CPUs: `0-15`; load-generator CPUs: `16-31`;
- load generator: nghttp2 `h2load` 1.69.0 with HTTP/3.

### Recycled-header value parameters

The candidate passed the two focused HTTP/3 tests. Six interleaved runs per
binary completed without failed requests.

| Variant | RPS rounds (millions) | Median | CPU/request median |
|---|---|---:|---:|
| pointer parameters | 6.023 / 5.691 / 5.671 / 5.843 / 5.930 / 5.963 | 5.886M/s | 3.3102us |
| value parameters | 5.848 / 4.973 / 6.046 / 6.071 / 5.571 / 5.928 | 5.888M/s | 3.2485us |

Throughput moved only 0.03%. CPU/request moved 1.86% in the favorable
direction, but paired throughput direction was unstable. The candidate did
not pass the throughput retention gate and was removed.

### Split owned STREAM header

The candidate stored the STREAM header in `quic_send_frame` and retained the
owned HTTP/3 payload separately. This removed the payload shift performed by
`vector::insert(begin, ...)`. Tests `test_quic_frame`,
`test_quic_loss_detection`, `test_http3_qpack`, and `test_http3_frame` passed.

The host entered a lower and unstable power state during the twelve-run
rotation. The interleaved comparison still moved both guarded metrics in the
wrong direction:

| Variant | RPS rounds (millions) | Median | CPU/request median |
|---|---|---:|---:|
| contiguous frame | 2.875 / 4.219 / 4.971 / 2.040 / 3.192 / 4.757 | 3.705M/s | 4.7219us |
| split header | 3.998 / 5.069 / 3.457 / 2.528 / 1.669 / 2.717 | 3.087M/s | 5.6320us |

The split representation reduced the median by 16.68% and increased
CPU/request by 19.27%. It was removed completely. The worktree returned to the
committed retained Q1 implementation.

### Exact continuation point

Q1 remains active. The next candidate must target a measured cost larger than
the rejected parameter and prefix-layout changes. Do not reintroduce either
candidate without a new profile showing a changed bottleneck.

## 2026-11-03 - Q1 - reject matching-field recycling

The candidate kept the previous request's regular headers separate, then
moved only matching names into the new request while decoding. This preserved
correct behavior when consecutive requests used different header sets and
reused string capacity for stable fields. `test_http3_qpack` and
`test_http3_frame` passed.

Three interleaved runs per binary completed with zero failed requests:

| Variant | RPS rounds (millions) | Median | CPU/request median |
|---|---|---:|---:|
| retained baseline | 5.517 / 5.205 / 5.945 | 5.517M/s | 3.5939us |
| matching-field recycling | 2.287 / 4.875 / 5.139 | 4.875M/s | 3.9269us |

Median throughput fell 11.64%, while CPU/request increased 9.27%. Repeated
ordered-map lookup, erase, element shifting, and reinsertion cost more than
the reused string capacity. The candidate and its temporary benchmark script
were removed completely.

## 2026-11-03 - Q1 - retain generic request-header storage slots

The retained candidate does not search the previous map by name. For each new
regular header, it takes the last available pair from the recycled map,
overwrites both strings, and inserts the pair into the new request. Removing
the last element does not shift the remaining map. Fields absent from the new
request stay outside it and are discarded, so no stale header is exposed.

Three interleaved runs per binary completed with zero failed requests:

| Variant | RPS rounds (millions) | Median | CPU/request median |
|---|---|---:|---:|
| retained baseline | 4.497 / 5.290 / 5.108 | 5.108M/s | 3.6873us |
| recycled storage slots | 4.872 / 5.311 / 5.491 | 5.311M/s | 3.5221us |

Median throughput improved 3.98%, while CPU/request fell 4.48%. All six runs
completed without an HTTP or transport error.

Correctness gates passed:

- focused QPACK and HTTP/3 frame tests: 2/2;
- QUIC-labelled suite: 24/24;
- HTTP/3-labelled suite, including lifecycle, interop, WebTransport,
  migration, multipath, PMTU, loss recovery, and client end-to-end: 33/33.
- complete configured Release suite: 100/100.

The temporary benchmark script was removed. The source candidate remains
because throughput and CPU/request passed in the same direction.

## 2026-11-03 - Q1 - reject complete request recycling

The candidate widened the retained storage from the two header maps to the
complete synchronous `http3_request`. It reset request state before decoding
and kept stable pseudo-field strings and body capacity. Focused QPACK and
HTTP/3 frame tests passed, and all six performance runs completed without an
error.

| Variant | RPS rounds (millions) | Median | CPU/request median |
|---|---|---:|---:|
| header-slot baseline | 4.712 / 5.615 / 5.750 | 5.615M/s | 3.3006us |
| complete request recycling | 3.999 / 5.628 / 5.573 | 5.573M/s | 3.4879us |

Median throughput fell 0.75%, while CPU/request increased 5.67%. Moving and
resetting the full request costs more than preserving its short pseudo-field
strings. The candidate was removed; generic header storage-slot reuse remains.

## 2026-11-03 - Q1 - retain one lookup per recycled header

The retained storage-slot path originally called `find()` before
`insert_or_assign()`. The second operation already handles duplicate fields,
so the first ordered lookup was redundant. Removing it leaves duplicate-header
semantics unchanged and saves one comparison walk per regular header.

Two interleaved rotations produced six runs per binary. All twelve runs
completed without an HTTP or transport error.

| Variant | RPS rounds (millions) | Combined median | CPU/request median |
|---|---|---:|---:|
| two lookups | 5.453 / 4.837 / 5.129 / 5.469 / 5.035 / 5.742 | 5.291M/s | 3.4567us |
| one lookup | 4.517 / 6.142 / 5.716 / 5.381 / 5.758 / 4.771 | 5.549M/s | 3.3766us |

Combined median throughput improved 4.87%, while CPU/request fell 2.32%.
The complete configured Release suite passed 100/100. The temporary benchmark
script and generated interop result were removed.

## 2026-11-03 - Q1 - reconcile request-header reuse

A profile of the slot-reuse candidate still attributed 2.17% of sampled CPU
to destruction of the request `header_map` storage. The slot path reused each
string but released the vector allocation passed into `request_from_frames`.
The existing implementation instead moves the complete map storage into the
new request and clears its elements, retaining vector capacity.

The first direct comparison used six interleaved runs per binary:

| Variant | RPS median | CPU/request median |
|---|---:|---:|
| string slots, one lookup | 5.942M/s | 3.206us |
| whole-map capacity with indexed fields | 6.110M/s | 3.124us |

Whole-map capacity improved throughput 2.81% and reduced CPU/request 2.56%.
All twelve runs completed with zero HTTP and transport errors.

Retaining header names and values across requests required a parallel seen
index so removed and duplicate headers stayed correct. In a second six-run
comparison, that candidate reduced median throughput 5.52% and increased
CPU/request 4.04%. It was removed.

The seen index was unnecessary once only vector capacity remained. A final
six-run direct comparison removed that index and its duplicate lookup:

| Variant | RPS median | CPU/request median |
|---|---:|---:|
| indexed whole-map capacity | 5.763M/s | 3.265us |
| simple whole-map capacity | 5.842M/s | 3.163us |

The simple path improved throughput 1.38% and reduced CPU/request 3.13%. All
twelve runs completed without errors. The working source was restored to the
original simple whole-map capacity implementation. The earlier string-slot
entries remain in this record as experiment history, but they are superseded
and are not part of the retained code or cumulative gain.

The next profile attributed 2.92% of samples to the benchmark adapter's
`std::to_string` call. Replacing it with stack `to_chars` plus
`response.body.assign()` reduced the six-run median throughput by 4.74% in a
direct interleaved comparison. The adapter change was removed. HttpArena's
production adapter has a different response path and already uses `to_chars`,
so this rejected local rewrite does not change its implementation.

## Entry template

Copy this section for every later session. Fill every field or write `not
available` with the reason.

```markdown
## YYYY-MM-DD - ITEM - short title

### Source identity

- cnetmod revision:
- cnetmod worktree state:
- HttpArena revision:
- baseline binary SHA-256:
- candidate binary SHA-256:

### Environment

- host and CPU:
- OS and kernel:
- compiler and standard library:
- Release flags and LTO:
- allocator:
- server workers and affinity:
- client threads and affinity:
- load generator revision:

### Hypothesis

### Code change

### Commands and artifacts

### Correctness results

### Performance rounds

| Variant | Profile | Connections | Round 1 | Round 2 | Round 3 | Median | CPU/request | Memory | p99 | Errors |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|

### Cross-profile gate

### Decision

### Exact continuation point
```

## 2026-11-03 - Q1 - reject automatic worker affinity

The local i9-14900K exposes 32 WSL virtual CPUs as 16 SMT core pairs. WSL does
not expose the host P/E classification, so the bounded curve used only 4, 8,
and 16 workers on server CPUs `0-15`; h2load stayed on CPUs `16-31`.

The unpinned medians were 2.816M/s, 5.078M/s, and 5.734M/s for 4, 8, and 16
workers. A second interleaved comparison enabled `server_context` automatic
worker affinity. Its 4-worker median fell 11.35%, its 8-worker median fell
1.45%, and its 16-worker median rose 2.20%. The 16-worker CPU/request estimate
rose about 0.7%, so that isolated throughput gain did not offset the lower
worker-count regressions.

The affinity change was removed. The measurements also showed a 3.8x spread
between the busiest and least busy active worker at 16 workers. Linux
`SO_REUSEPORT` connection distribution is therefore a larger Q1 concern than
thread migration, but any replacement must preserve stable QUIC connection
ownership.

## 2026-11-03 - Q1 - reject borrowed static response headers

A non-owning static-header view removed the per-request `shared_ptr` reference
count from the local H3 adapter while preserving the existing owning field.
The focused frame test passed. Three interleaved rounds then ran at 4, 8, and
16 workers.

The 8- and 16-worker medians moved about 4% upward, but their paired rounds did
not keep the same direction. More importantly, the 4-worker median fell about
13.6%. The machine slowed during the sequence, and the candidate did not pass
the cross-worker gate under that noise. The API and adapter changes were
removed rather than exposing a lifetime-sensitive fast path without a stable
gain.

## 2026-11-03 - Q1 - retain owned prepared responses

The next candidate encoded the complete static QPACK HEADERS frame and DATA
frame once. The first implementation sent the wire image through QUIC shared
storage. Its 4-worker median fell from 3.30M/s to 2.92M/s, so that form was
removed. For a response of only a few bytes, the shared owner and pending-range
scheduler cost more than a small copy.

The retained form copies the prepared bytes into the existing owned inline-send
buffer. It still removes per-request status conversion, QPACK encoding, and
HTTP/3 frame assembly. A protocol check with curl returned the same status,
content type, and body through both paths. `test_http3_frame` and
`test_quic_frame` also passed.

Three interleaved rounds used server CPUs `0-15`, client CPUs `16-31`, 64
connections, 64 streams per connection, a two-second warm-up, and a five-second
measurement:

| Workers | Baseline median | Prepared median | Paired median change | CPU/request change |
|---:|---:|---:|---:|---:|
| 4 | 3.021M/s | 3.326M/s | +10.1% | -9.1% |
| 8 | 4.899M/s | 5.134M/s | +4.8% | -4.8% |
| 16 | 6.518M/s | 6.294M/s | +2.8% | -8.7% |

The 16-worker absolute medians crossed because the middle pair moved sharply
with host scheduling. Two of its three matched pairs favored the candidate,
and the paired median remained positive. CPU/request also improved, so the
candidate passed the local hybrid-CPU gate. The official separated load
generator remains the final throughput measurement.

## 2026-11-03 - Q2 - reject cached content-length inline send

Cached static responses keep `content-length` inside their immutable QPACK
block. A candidate retained the parsed length beside that block, which allowed
the synchronous server path to commit the response without creating a send
coroutine.

The official twenty-file URI list and Brotli preference were used for three
interleaved rounds at 4, 8, and 16 workers. Throughput medians moved about
-0.7%, -0.7%, and +6.9%. At 16 workers, however, the three matched pairs moved
-8.9%, +6.9%, and +0.02%, so the apparent absolute-median gain was not stable.
The lower worker counts also failed the retention gate.

The QPACK metadata and inline-send changes were removed. Static-H3 already
reuses QPACK fields and immutable file bodies; its remaining cost is in QUIC
fragment scheduling, packet protection, and UDP submission rather than the one
send coroutine removed by this experiment.

## 2026-11-03 - Q2 - reject cached-path validation deferral

The static handler previously built and traversed a `filesystem::path` before
looking up a cache entry. A candidate moved that work after the fresh-cache
return. This remained safe because entries are inserted only after the same
boundary check succeeds, and stale entries still repeat the check before disk
access.

The 4-worker median improved only 0.6%, below the retention threshold. The
8-worker matched median fell 1.7% during a sustained host-frequency decline.
At 16 workers throughput improved about 3.4% by matched median, but median
CPU/request regressed about 4.5%. The candidate therefore did not improve all
required dimensions and was removed.

## 2026-11-03 - H1 - reject shared prepared integer responses

The HttpArena adapter was changed to prepare every integer response from zero
through 2047 at startup. Values outside that range retained the normal
conversion path, so randomized validation and negative inputs remained valid.
This reused the framework's existing `prepared_response` API and removed
response serialization for the official baseline values.

Three interleaved rounds ran at 4, 8, and 16 workers. The 4-worker median
improved about 2.2%, but the 8-worker median fell about 4.3%. Two of the three
8-worker pairs regressed, and their server CPU per response increased by about
4%. The 16-worker result was unstable and included a large third-round
regression.

The prepared object stores both its body and encoded HTTP/1 response in
`shared_ptr`. Every request therefore increments and decrements two reference
counts. The official workload concentrates those operations on responses 55
and 75, which creates shared cache-line contention as worker count rises. The
adapter change was removed. A later response fast path must avoid shared
ownership traffic without weakening the public lifetime contract.

A follow-up placed 256 prepared responses in thread-local storage. This
removed cross-worker reference-count sharing, but the 4-worker median fell
about 2.5%. The later worker counts were not run because the first required
tier had already failed. That candidate was also removed.

## 2026-11-03 - H1 - reject single-pass query summation

The adapter's generic query summation was changed from two bounded searches
per field to one character scan. Random values, malformed fields, signed
values, and the normal GET/POST workload were checked before each run.

At 4 workers the median was effectively unchanged. The 8-worker absolute
median improved about 1.3%. The 16-worker absolute median improved about 1.4%,
but two of its three matched pairs regressed and its paired median fell about
1.3%. The scan rewrite was removed because the cross-worker direction was not
stable.

## 2026-11-03 - W4 - reject direct single borrowed frame access

The ordinary echo path already borrows the masked receive frame, rewrites its
header in place, and sends that storage without copying the payload. A focused
profile showed remaining samples in the small vector used to expose borrowed
frames to the gather writer. A candidate bypassed that vector when exactly one
frame was queued.

`test_websocket_frame` passed. Three interleaved ordinary-echo rounds then ran
at 4, 8, and 16 workers. The median changes were about +0.5%, -1.6%, and +0.3%.
CPU per response improved at 4 workers, regressed at 8 workers, and improved
slightly at 16 workers. The change was removed because the 8-worker tier
regressed and neither positive tier passed the throughput threshold.

## 2026-11-03 - W5 - reject basic masked-frame parser specialization

A specialized branch decoded complete, unfragmented, masked text and binary
headers directly before falling back to the full RFC parser. The focused frame
test passed. Ordinary echo medians moved about +0.7%, -2.7%, and approximately
zero at 4, 8, and 16 workers. The branch was removed because its extra dispatch
cost exceeded the saved general parsing work at 8 workers.

## 2026-11-03 - W6 - reject larger low-latency submission batches

Raising the io_uring low-latency write threshold from two SQEs to four improved
ordinary echo throughput by about 4.5%, 3.1%, and 3.9% at 4, 8, and 16 workers.
Server CPU per response fell by roughly 4% in all three tiers. Pipeline echo
was neutral to positive. Short-lived echo, however, regressed about 2.4% at 8
workers and 2.0% at 16 workers, with corresponding CPU increases. The global
threshold change was removed.

A follow-up retained threshold two for the first ten messages and selected
threshold four only for sustained connections. Its independent rerun reduced
the 16-worker ordinary-echo median about 3.4% and increased CPU per response
about 3.6%. That adaptive policy and its new public enum value were removed as
well. The existing threshold-two contract remains unchanged.

## 2026-11-03 - J1 - reject gzip level one

The JSON compression adapter was changed from Brotli quality two to gzip level
one. Three interleaved rounds at 4, 8, and 16 workers raised raw throughput by
about 2.0-7.5%. The encoded responses were substantially larger, however. The
three official request shapes grew from 989, 1349, and 1600 bytes to 1126,
1627, and 1958 bytes.

HttpArena scores this profile with the square of the bytes-per-response ratio.
The larger gzip bodies therefore reduce the effective score by roughly 25%
even after the raw throughput gain. The candidate was removed, and Brotli
quality two remains enabled.

## 2026-11-03 - T1 - reject the last HPACK encode memo

The connection encoder saved its most recent header block only when encoding
it did not modify the dynamic table. Fixed two-byte responses improved about
3.9% at 4 workers and 1.9% at 8 workers. At 16 workers throughput was flat,
while CPU per request improved about 1.8%.

The required rotating JSON-H2C gate exposed the cost on cache misses. Its first
two matched 4-worker rounds regressed about 1.4% in both throughput and CPU per
request. The candidate was stopped at that tier and removed. Fixed responses
need a path selected before generic header construction; adding a memo lookup
inside the generic HPACK encoder penalizes dynamic responses.

## 2026-11-03 - T1 - reject the text response HPACK cache

A narrower follow-up cached only consecutive `200 text/plain` response blocks
with the same body length. It bypassed generic field comparison for JSON and
other response types. The focused HTTP/2 stream tests passed.

The first 4/8/16 sweep was distorted by sustained host-frequency decline. An
ABBA rerun at 8 workers added five-second cooling intervals. Its four matched
pairs moved -3.5%, -0.3%, +1.5%, and -4.0%; the paired median was about -1.9%,
and CPU per request moved in the same direction. The cache and its session
state were removed.

## 2026-11-03 - T1 - reject borrowed static HPACK headers

A third candidate added an explicit non-owning HPACK block. Unlike the two
automatic caches, it added no lookup to unrelated responses and avoided
shared-pointer reference counts. The adapter selected a prepared block by the
integer body's digit count.

At 4 workers the three matched rounds moved about -0.9%, -0.8%, and -3.4%,
with worse CPU per request. The 8-worker rounds were approximately flat. A
static-table-only block is larger than the connection encoder's steady-state
dynamic references, so the saved encoding work did not offset the additional
wire bytes. The API and adapter use were removed.

## 2026-11-03 - G3 - retain the stock nginx HTTP/3 edge

The published cnetmod Gateway-H3 rows spend 2654% proxy CPU versus 343% server
CPU at 64 connections, and 2063% versus 251% at 256 connections. The leading
four entries use the stock nginx HTTP/3 module, while the Caddy-backed entries
form a separate 59-92K/s cluster. This comparison isolated the edge before any
adapter change was made.

The local A/B held the cnetmod server image, database, request list, duration,
and CPU split constant. The proxy received CPUs 0-7, the server received 8-15,
and the load generator received 16-31. Each connection count ran three times.
At 64 connections, the best Caddy and nginx results were 11,038 and 16,950
RPS. At 256 connections, they were 7,077 and 15,934 RPS. Every response was
2xx.

The retained HttpArena adapter now uses nginx 1.27 with HTTP/3 `reuseport`, one
worker per cpuset CPU, a 2048-connection keep-alive upstream pool, and the same
two-service topology. The existing bounded stable-response compression cache
remains enabled on the cnetmod backend.

A follow-up changed only the proxy cpuset and tested 4, 8, and 16 workers. The
64-connection medians were 5.30K, 10.65K, and 10.37K RPS. The 256-connection
medians were 6.14K, 6.98K, and 13.19K RPS. Individual rounds were noisy on the
hybrid local CPU, but four workers clearly under-provisioned the edge and the
largest tier produced the best combined result. The official 32/32 proxy and
server split therefore remains unchanged.

## 2026-11-03 - G4 - retain nginx QUIC GSO

The nginx HTTP/3 listener was rebuilt with `quic_gso on`. The comparison used
the same server image, Postgres instance, twenty-URI request list, and CPU
partitions. Each candidate ran three times at 4, 8, and 16 proxy workers for
both 64 and 256 connections. Baseline and candidate runs were interleaved.

At 4 workers, the 64- and 256-connection medians improved from 9.54K and 6.71K
to 11.46K and 10.39K RPS. At 8 workers, they improved from 10.00K and 11.79K to
16.95K and 15.92K. At 16 workers, they improved from 10.04K and 10.18K to
21.68K and 20.79K. The gains were 20.07%, 54.94%, 69.54%, 35.01%, 115.98%,
and 104.16%. Every measured response was 2xx.

The candidate is retained because every required tier improved. The target
tracker applies only the smallest 20.07% gain so that local hybrid-CPU scaling
is not presented as an official-host prediction.

## 2026-11-03 - G5 - reject larger QUIC socket buffers

The QUIC listeners were given explicit 1 MiB receive and send buffers. At four
workers, the 64-connection median moved from 11.43K to 11.43K RPS, while the
256-connection median moved from 10.36K to 10.37K. Both changes were about
0.1%, below the retention threshold. The remaining worker tiers were stopped,
and the buffer directives were removed to avoid multiplying idle kernel memory
across every reuseport socket.

## 2026-11-03 - G6 - reject disabling proxy buffering

The dynamic upstream location was tested with `proxy_buffering off`. At four
workers and 64 connections, the baseline and candidate medians were 11.43K and
11.50K RPS, a 0.56% change. The first 256-connection pair moved from 10.36K to
10.30K RPS. The experiment stopped at that tier because it did not cross the
1% retention threshold and had already produced a negative pair. Default
nginx buffering was restored.

## 2026-11-04 - H3 - align async pressure with the official profile

The earlier timer experiments used only 1,024 connections. This rerun held
512 connections per worker, matching the approximate per-worker pressure of
the official 32,000-connection and 64-worker profile.

Raising `CNETMOD_IOURING_CQE_TICK_LIMIT` from 256 to 1024 moved the 4-worker
three-round response-count median from 1,954,889 to 1,954,696, about -0.01%.
Raising `CNETMOD_IOURING_SUBMIT_BATCH` from 16 to 64 moved a separate baseline
median from 1,958,176 to 1,954,199, about -0.20%. Both configurations were
rejected at the first worker tier.

The baseline scaling curve used 2,048, 4,096, and 8,192 connections at 4, 8,
and 16 workers. Ten-second response counts were 1,962,093, 3,791,440, and
7,212,847 in the recorded rounds, corresponding to roughly 95.5%, 92.6%, and
88.0% of the ten-millisecond theoretical limits.

A second curve fixed the server at 16 CPUs and 8,192 connections. Four, eight,
and sixteen workers produced about 318K, 607K, and 718K RPS. Reducing the
worker count therefore does not recover the scaling loss. The async path keeps
the default CQE limit, submit batch, and one worker per eligible CPU.

## 2026-11-04 - H1 - compare kron and zix hot paths

The source comparison locked kron to `02f662f` and zix to `8b849c6`, matching
their current HttpArena integrations. Ring depth, `NO_SQARRAY`, adaptive
completion waits, busy polling, asynchronous close, a thread-local receive
buffer, and a sharded connection registry were tested separately. None passed
the 1% all-tier gate. The full mapping is recorded in
`httparena-leader-source-comparison.md`.

The profile was first mis-symbolized because a PIE file offset was used as a
virtual address. Correcting the executable segment delta placed the samples in
the H1 parser, multishot receive completion, response reset, and io_uring run
loop. No tracing or WebSocket code executes in the baseline path.

## 2026-11-04 - H1 - reject borrowed request input

The request parser borrowed an io_uring provided buffer through request
handling and copied only when another receive had to extend fragmented input.
The official mixed request set remained correct. At four workers the median
throughput improved about 2.8%, but P99 worsened about 6.5%. At sixteen workers
throughput fell about 4.2%. The implementation was removed because it delayed
buffer-ring returns under concurrent load.

## 2026-11-04 - H1 - reject compact parser fields

Request-line and header offsets were narrowed from 64 to 32 bits. This reduced
each header field from 40 to 20 bytes. A no-LTO diagnostic build looked
positive, but the required Clang 23 Release + ThinLTO run moved about -2.3%,
-1.7%, and +0.7% at 4, 8, and 16 workers. The layout change was removed.

## 2026-11-04 - H1 - reject moving the initial probe string

The initial 8 KiB protocol probe was received into a string and moved into the
H1 parser, removing the first array-to-string copy. The first version also
zero-filled the string and was immediately corrected with C++23
`resize_and_overwrite`. The corrected Release + ThinLTO candidate still moved
the 4-worker median down and the 8-worker median by about -6.5%. The original
uninitialized array plus connection-local reusable parser storage was restored.

## 2026-11-04 - H1 - reject a separate borrowed request-view route API

An exact synchronous route API received a borrowed request view and the
response builder directly. Without middleware, HTTP/1 cleartext, HTTP/1 TLS,
and HTTP/2 skipped `request_context`; middleware retained the ordinary adapted
path. A follow-up also bypassed generic matching for exact view routes.

The first three-tier run was noisy and produced paired median changes of about
+3.5%, +3.7%, and +0.8% at 4, 8, and 16 workers. The exact-match follow-up
moved the 4-worker paired median about -3.4%. The extra route field, branch, and
handler indirection did not produce a stable end-to-end reduction. The API,
transport branches, and adapter use were removed.

## 2026-11-04 - H1 - reject response-body capacity reuse in convenience APIs

`request_context::text/json/html` passed their views directly to the reusable
response body instead of constructing a temporary string and moving it. The
compressed JSON workload moved +0.1%, -0.7%, and +0.4% in three paired
4-worker rounds. The median was below the 1% gate. Small baseline responses
also showed no benefit, so the change was removed.

## 2026-11-04 - H1 - reject a two-entry connection-local route cache

Each HTTP/1 connection cached its two most recent exact method/path matches.
This avoided the shared exact-route hash for the official GET/POST rotation
without sharing mutable state between workers. Three 4-worker pairs moved
about +0.28%, +0.01%, and +6.23%; CPU per request had a median improvement of
only about 0.44%. The last pair coincided with severe host tail-latency noise,
so it was treated as an outlier. The cache was removed before the 8/16-worker
tiers.

## 2026-11-04 - H1 - reject a GET/POST request-line shortcut

The parser recognized GET/POST over HTTP/1.1 before its generic method and
version chains. All other methods and versions retained the original fallback.
Three Clang 23 Release + ThinLTO pairs at four workers moved about -3.6%,
-0.1%, and -3.9%. CPU per request regressed in the same direction. The larger
hot function and its extra dispatch outweighed the removed comparisons, so the
shortcut was removed.

## 2026-11-04 - H1 - reject bitmap-only response header presence

The response builder used its common-header bitmap as the only presence state
and retained inactive string values across reset. At four workers the three
paired throughput changes were about +4.8%, +3.0%, and +1.3%, while median
CPU/request improved about 3.5%. The result did not scale: eight-worker pairs
were about +3.2%, -1.1%, and -3.4%, and sixteen-worker pairs were about -0.1%,
-6.3%, and -6.6%. The change was removed.

## 2026-11-04 - H1 - reject a direct multishot receive awaitable

`io_uring_multishot_recv::async_next()` returned a direct awaitable instead of
creating a nested `task` coroutine. The public call expression and result type
at the `co_await` site stayed unchanged. Four-worker paired throughput had a
median near +0.9%, below the gate. Eight-worker pairs were about -5.6%, +0.8%,
and -6.9%. CPU/request fell while completed requests also fell, which indicates
that the changed suspension layout reduced useful wakeup progress. The task
implementation was restored.

## 2026-11-04 - H1 - reject combined parser metadata compression

The common-header slots were narrowed from 64 to 16 bits, then combined with
32-bit header offsets and lengths. The protocol already caps request headers at
16 KiB, so both representations were range-safe. The combined four-worker
pairs moved about +0.3%, -3.3%, and +1.9%; median throughput improved only
about 0.3%, and CPU/request did not improve consistently. The representation
change was removed before higher tiers because it failed the first-tier gate.

## 2026-11-06 - H1 - reject contiguous provided-buffer storage

The buffer ring used one contiguous byte allocation instead of a vector of
individually allocated blocks. The candidate built with Clang 23.1.3,
Release and ThinLTO. The initial 4,096-connection wrk diagnostic reported
connection errors for both binaries and was discarded. At 1,024 connections,
three error-free four-worker pairs produced these results.

| Round | Baseline RPS | Candidate RPS | Baseline CPU us/request | Candidate CPU us/request |
|---|---:|---:|---:|---:|
| 1 | 407,442 | 406,182 | 7.4366 | 7.3028 |
| 2 | 364,111 | 338,993 | 7.8376 | 8.4515 |
| 3 | 336,295 | 357,486 | 8.4896 | 7.9374 |

The paired throughput median was about -0.31%. The candidate was removed.
The local result does not establish a general advantage for either layout.

## 2026-11-06 - H2 - reject thread-local receive-service lookup cache

Each connection currently acquires the process-wide registry latch when
looking up its loop's shared receive service. A thread-local weak reference,
keyed by the context instance id, bypassed that registry on cache hits.
The official gcannon tool was built at
`11c802b2bdfe9af2fac4ac2571ae2de4c530cc62` and used the adapter repository's
three raw GET/POST templates with `-r 10`, 512 connections, 16 generator
threads, a two-second warm-up and eight-second measured rounds. Server CPU
sets were 0-3 or 0-7, and the generator used 16-31. These are local scaled
diagnostics, with fewer connections and a shorter duration than the full
official run.

| Workers | Round | Baseline responses | Candidate responses | Baseline CPU ticks | Candidate CPU ticks |
|---|---:|---:|---:|---:|---:|
| 4 | 1 | 1,528,828 | 1,521,595 | 2,127 | 2,149 |
| 4 | 2 | 1,452,579 | 1,457,698 | 2,160 | 2,139 |
| 4 | 3 | 1,446,164 | 1,433,126 | 2,165 | 2,209 |
| 8 | 1 | 1,475,078 | 1,509,844 | 2,871 | 2,769 |
| 8 | 2 | 1,567,563 | 1,470,609 | 2,768 | 2,666 |
| 8 | 3 | 1,594,414 | 1,599,094 | 2,734 | 2,685 |

Every completed response was 2xx. Paired throughput medians were about
-0.47% at four workers and +0.29% at eight workers. The cache failed the
retention gate and was removed. Registry contention remains a possible cost,
but this experiment did not demonstrate a stable end-to-end gain.

## 2026-11-09 - J2 - reject direct JSON response generation in the adapter

The adapter's `json_response()` reused its existing `respond_json()` helper.
This replaced a temporary `json::write()` result with `generate_body()` and
`json::write_to()`. Both binaries used Clang 23.1.3 Release + ThinLTO and the
same dataset. Baseline and candidate alternated in AB/BA/AB order. The server
used CPUs 0-3 or 0-7, with the generator on CPUs 16-31.

The H2C diagnostic used all seven official count/multiplier pairs, 256
connections, 32 streams per connection, 16 generator threads, two seconds of
warm-up and eight measured seconds. This scales down the official connection
count and duration. All rounds reported zero failed, errored or timed-out
requests. A 50-item response with multiplier three compared byte-identically.

| Workers | Round | Baseline RPS | Candidate RPS | Baseline CPU ticks | Candidate CPU ticks |
|---|---:|---:|---:|---:|---:|
| 4 | 1 | 661,232 | 706,520 | 3,985 | 3,992 |
| 4 | 2 | 688,716 | 647,167 | 3,999 | 3,994 |
| 4 | 3 | 670,831 | 679,059 | 3,994 | 3,999 |
| 8 | 1 | 964,395 | 938,410 | 7,981 | 7,993 |
| 8 | 2 | 993,792 | 991,230 | 7,969 | 7,980 |
| 8 | 3 | 972,444 | 945,276 | 7,976 | 7,984 |

Ticks include the warm-up interval, so they are reported as raw process CPU
counts rather than measured-window CPU/request. Paired throughput medians
were about +1.23% at four workers and -2.69% at eight workers.

The TLS diagnostic used the official `json-tls-rotate.lua` with wrk, four
server workers, 512 connections, 16 generator threads and eight-second runs.
No socket or non-2xx errors were reported. Baseline RPS was
222,950.98 / 217,826.82 / 226,433.11. Candidate RPS was
197,286.00 / 222,157.32 / 205,413.12. The paired median was about -9.28%.

The generic candidate was removed. The result does not identify allocation as
the cause of the regression. No sixteen-worker run was needed after the
eight-worker H2C regression. The existing H3 candidates remain separate.

Test setup also exposed proxy variables routing curl's localhost health check
through port 7897, and CRLF in the Windows URI file rejected by h2load. Health
checks used explicit proxy bypass and bounded timeouts. H2C passed the seven
URIs as arguments. Setup failures were excluded from measured results.

## 2026-11-09 - M1 - same-binary calibration and HTTP/1 network path

### Reproduction

Added `testing/bench/http1_calibration.sh` and
`testing/bench/http1_calibration_report.py`. Each tier runs three adjacent A/A
pairs of the identical executable, with a separate server lifecycle per run.
The test uses the official gcannon mixed raw templates, 512 connections,
pipeline one, 16 generator threads, two seconds of warm-up and eight measured
seconds. Server CPUs are 0-3/0-7/0-15 and generator CPUs are 16-31.
The script samples process CPU ticks only around the measured generator call.
The report uses successful response counts and the generator's duration,
rejects non-2xx responses and reported errors, and calculates CPU/request.
The generator prints duration at two-decimal precision, so small rounding error
remains in calculated RPS. Raw logs are retained.

Executable SHA-256 before and after the first complete run was
`df8b070eac503d72cb5a7173628e605da980b0b7bfb157c70e2990114d38041d`.
Generator SHA-256 was
`48d5fa257ca5559f2da88138ff2016adb3191914e3a685ca7e9be0a355eddf2e`.
All reported calibration rounds passed the successful-response/error check.
Health checks occasionally failed while the new listener was starting, then
passed before warm-up. Those probes are excluded from measured counts.

### Initial A/A results

| Workers | A/B RPS, pair 1 | A/B RPS, pair 2 | A/B RPS, pair 3 | Largest absolute paired change |
|---|---|---|---|---:|
| 4 | 421,068 / 436,882 | 443,806 / 442,712 | 433,722 / 403,901 | 6.88% |
| 8 | 414,617 / 371,862 | 349,413 / 346,614 | 413,608 / 381,746 | 10.31% |
| 16 | 332,240 / 360,437 | 330,161 / 313,370 | 362,193 / 253,516 | 30.01% |

These runs cannot support a one-percent retention threshold. The eight-worker
paired median was -7.70% even though both labels executed the same file.
Windows CPU samples during testing reached 99.6-100%. Available physical RAM
was roughly 4.2-4.4 GiB. A short process sample also found active
`quark_cloud_drive` and `dllhost`; it does not quantify their contribution to
the measured drift. WSL exposes neither usable frequency readings nor thermal
sensors here. Guest CPU topology does not establish physical P/E-core placement.

### Mirrored-loopback discovery

`ip route get 127.0.0.1` returned a next hop of `169.254.73.249`, interface
`loopback0`, table 127. The first profile contained Hyper-V `netvsc` calls,
66.12% kernel samples and 26.38% executable samples. Major executable sample
addresses symbolized to the H1 request coroutine, `async_write`, response reset,
parser consume and multishot receive. These are sampling shares, not measured
allocation counts or exact coroutine-resume counts.

Changing only the destination to 127.0.0.2 selected Linux `lo`, but its default
source remained 127.0.0.1. Return traffic therefore still traversed mirrored
loopback. The second complete 4/8/16-worker calibration retained large paired
changes of 8.20%, 16.68% and 11.35%. Its profile still contained netvsc calls.

A temporary exact local route then selected source 127.0.0.2 as well:

```bash
ip route add local 127.0.0.2/32 dev lo src 127.0.0.2 table local
```

`ss -tn` confirmed both client and server addresses were 127.0.0.2. Three
eight-worker pairs produced these results with the same executable.

| Pair | A RPS | B RPS | A CPU us/request | B CPU us/request |
|---|---:|---:|---:|---:|
| 1 | 1,443,551 | 1,585,814 | 5.453 | 4.947 |
| 2 | 1,447,901 | 1,440,782 | 5.433 | 5.427 |
| 3 | 1,037,632 | 1,196,442 | 7.410 | 6.461 |

The route correction materially changes local test cost, but the remaining
15.31% maximum paired difference still fails a precision gate. The profile
contained 84.60% kernel and 11.14% executable samples, with
`_raw_spin_unlock_irqrestore` at 26.02%. The higher kernel share accompanies a
different workload rate and does not by itself mean higher absolute kernel
cost/request. No perf samples were lost. Profiles were collected separately
from throughput rounds at 199 Hz with 2 KiB DWARF stacks. They total about
40 MB. The exact temporary route was deleted after testing, restoring the
original source-selection behavior.

### Decision and evidence locations

No runtime change is retained from calibration. Previous one-to-three-percent
local movements need independent confirmation under a calibrated setup before
being used as leaderboard projections. This calibration does not invalidate
published independent results. It also does not isolate a cause for every
earlier candidate regression.

Raw logs, CPU ticks, topology, hashes, memory snapshots and profiles are in:

- `/home/cnetmod-http1-calibration-20261109`;
- `/home/cnetmod-http1-calibration-lo-20261109`;
- `/home/cnetmod-http1-calibration-local-source-20261109`.

Use `HTTP1_HOST` to choose a target and `HTTP1_WORKER_COUNTS` to select tiers.
The original run did not change routes automatically. A same-host Linux-loopback experiment must
verify source and destination routing as well as connected peer addresses.
The report accepts full or single-tier runs. The measurements above establish
the current noise range, not a statistical confidence bound from three pairs.

## 2026-11-09 - M2 - controlled repeatability review

The review tested process reuse, fewer generator threads, Windows boost mode,
an isolated network namespace, longer warm-up and a single-SMT generator mask.
Every row below uses the unchanged M1 executable hash. These are same-binary
controls, so their differences cannot be credited to a source optimization.

| Control | Workers | Pairs | Largest absolute paired RPS difference | Result |
|---|---:|---:|---:|---|
| Exact-source Linux loopback, persistent server, four generator threads | 4 | 3 | 7.71% | Precision gate failed |
| Exact-source loopback, persistent server, eight generator threads, boost disabled | 4 | 3 | 14.98% | Diagnostic only, footer failed |
| Isolated network namespace, persistent server, eight generator threads | 4 | 3 | 6.73% | Precision gate failed |
| Network namespace, persistent server, eight generator threads, boost disabled, 20-second preheat | 4 | 3 | 26.76% | Precision gate failed |
| Same controls | 8 | 3 | 53.81% | Precision gate failed |
| Same controls | 16 | 3 | 4.57% | Precision gate failed |
| Same controls, generator mask 16,18,20,22,24,26,28,30 | 8 | 3 | 36.46% | Precision gate failed |

The measured window was 12 seconds per round, with a separate two-second
warm-up. The 20-second preheat ran once per worker tier where indicated.
All completed rounds passed the report's status/error checks. CPU/request
and complete throughput values remain available in the raw logs through the
report script. No control was selected by dropping an unfavorable pair.

The namespace control used `unshare --net` and enabled only that namespace's
loopback device. It had its own local routes, removing mirrored-loopback and
existing namespace firewall rules as explanations for those runs. The large
remaining differences were not assigned to a specific hardware or scheduler
cause. A Windows sample reported performance-limit flags zero and a 100%
performance limit; this does not establish the absence of every possible
frequency or virtualization effect. The generator source does not explicitly
pin each worker. Restricting its mask to one guest-reported sibling per core
also failed to make the paired results repeatable.

### Temporary host changes and restoration

The active plan was Balanced, GUID `381b4222-f694-41f0-9685-ff5bb260df2e`.
Its AC `PERFBOOSTMODE` was temporarily changed from 2 to 0 for the indicated
experiments, then restored to 2 in PowerShell `finally` blocks. The final read
confirmed AC=2 and DC=2. No process was stopped or reprioritized to clear host
load. Exact-source loopback routes were removed, and temporary network
namespaces ended with their processes. Final checks found no benchmark server
or generator still running.

One early boost diagnostic encountered an EOF syntax error in its footer
because the shell script was edited while its existing process was still
reading the file. Its six raw rounds are retained as diagnostic evidence, but
the run is excluded from formal completion claims. The exit cleanup restored
the route, and PowerShell restored the boost setting. Subsequent controlled
runs used an unedited script throughout and completed successfully.

### Review outcome

The requested one-percent local precision has not been achieved. Historical
small gains and small regressions therefore remain unconfirmed, including
previous local ranking projections. The tracker now labels those columns as
historical extrapolations rather than verified current results. Published
independent measurements remain separate. Existing experimental runtime
changes have not been promoted or removed based on these inconclusive controls.

Evidence directories under `/home` are:

- `cnetmod-http1-steady-aa-20261109`;
- `cnetmod-http1-fixed-power-aa-20261109` (diagnostic footer failure);
- `cnetmod-http1-netns-aa-20261109`;
- `cnetmod-http1-controlled-aa-20261109`;
- `cnetmod-http1-single-sibling-aa-20261109`.

The reusable script now supports `HTTP1_NETNS=1`, `HTTP1_THREADS`,
`HTTP1_GENERATOR_CPUS`, `HTTP1_REUSE_SERVER=1`, `HTTP1_PREHEAT`,
`HTTP1_DURATION` and `HTTP1_PROFILE=0`. `HTTP1_LOCAL_SOURCE=1` is an explicit
option for the exact 127.0.0.2 source route, with cleanup on exit. The script
does not change Windows power settings. Defaults retain the original M1
parameters so that experiments can be reproduced by their recorded settings.

## 2026-11-09 - S1 - HTTP/1 send coroutine experiment

An experimental io_uring send awaitable stored its operation in the HTTP/1
connection coroutine and bypassed the `async_write()` task on ordinary writes.
Partial writes kept the existing remainder/cancellation path. The candidate
built with Clang 23 Release + ThinLTO. Focused stream-write validation passed,
including direct sends, zero-length sends, a closed peer, partial sends,
backpressure and cancellation. Router/parser/response tests passed 91 cases.
HttpArena `validate-frag.py` passed all nine shapes and 1,047 split offsets
with its 200ms pause in an isolated network namespace.

The A/B diagnostic used namespace-local loopback, four server workers on 0-3,
eight generator threads on 16,18,20,22,24,26,28,30, 512 connections, the three
official raw templates, a two-second warm-up and 12 measured seconds. Pair
order was AB/BA/AB. Power settings were left unchanged.

| Pair | Baseline RPS | Candidate RPS | Baseline CPU us/request | Candidate CPU us/request |
|---|---:|---:|---:|---:|
| 1 | 1,040,523 | 1,046,248 | 3.875 | 3.851 |
| 2 | 966,404 | 938,269 | 4.168 | 4.281 |
| 3 | 482,200 | 1,001,127 | 8.318 | 4.021 |

The +107.62% third-pair difference is within the kind of disturbance already
observed in same-binary controls. The median was only +0.55%. There is no
stable throughput evidence supporting retention. The awaitable API, transport
branch and experimental test additions were removed. The reduced child-task
count in the source is not presented as a measured allocation-count result.

The initial partial run under `cnetmod-http1-direct-send-ab-20261109` was
aborted during validation setup and excluded. The complete result is in
`/home/cnetmod-http1-direct-send-clean-ab-20261109`. Temporary validation
targets needed explicit ThinLTO/mold link options; after correction, the tests
passed. No focused test targets remain in the adapter's CMake file.

## 2026-11-09 - S2 - immediate send retested on isolated Linux loopback

The non-cancellable io_uring `async_write()` tried a nonblocking
`send(MSG_DONTWAIT | MSG_NOSIGNAL)` on its owner loop. EAGAIN/EWOULDBLOCK/EINTR
fell back to the ordinary queued operation. Partial writes still returned the
exact written count. The existing partial-write/backpressure/cancellation
suite passed, and official fragmentation validation again passed 9/9 shapes
and all 1,047 offsets. The experiment added no API and changed no power setting.

Using the same diagnostic parameters as S1 gave these three clean pairs.

| Pair | Baseline RPS | Candidate RPS | Baseline CPU us/request | Candidate CPU us/request |
|---|---:|---:|---:|---:|
| 1 | 978,468 | 825,569 | 4.116 | 4.880 |
| 2 | 1,092,393 | 890,160 | 3.689 | 4.529 |
| 3 | 1,079,919 | 957,520 | 3.725 | 4.202 |

Every pair declined, with a paired median near -15.63%. The fast path was
removed at the first tier. This supplies isolated-loopback evidence against
this particular implementation in addition to the earlier mirrored-network
diagnostic. It does not establish a general ranking between syscall/reactor
designs. Raw logs are in `/home/cnetmod-http1-immediate-netns-ab-20261109`.

## 2026-11-09 - J3 - JSON view scratch storage and same-profile A/A

Inspection confirmed the direct JSON string encoder already uses eight-byte
plain-ASCII scans. No duplicate encoder was introduced. The adapter's
`json_response()` instead reused a thread-local array of 50 borrowed item
views, avoiding per-request initialization of all unused slots. Serialization
completed synchronously before reuse. The array occupied 5,200 TLS bytes in
the candidate executable. Each field of each emitted view was still populated
and every response still serialized afresh.

The H2C test used the seven official count/multiplier pairs, 256 connections,
32 streams per connection, eight generator threads on one guest-reported SMT
sibling per core, four server workers, two seconds of warm-up and eight
measured seconds. Both processes ran in a network namespace with only Linux
loopback. Seven response bodies compared byte-identically after every pair.
All rounds reported zero failed/errored/timed-out requests.

| Pair | Baseline RPS | Candidate RPS | Baseline CPU ticks | Candidate CPU ticks |
|---|---:|---:|---:|---:|
| 1 | 908,540 | 931,996 | 3,899 | 3,985 |
| 2 | 885,912 | 923,668 | 3,989 | 3,984 |
| 3 | 886,348 | 902,984 | 3,985 | 3,988 |

CPU ticks include warm-up. The paired throughput median was about +2.58%.
The same-profile A/A used the baseline executable for both labels.

| Pair | A RPS | B RPS |
|---|---:|---:|
| 1 | 763,568 | 696,422 |
| 2 | 741,328 | 528,380 |
| 3 | 672,952 | 790,396 |

Its paired changes were approximately -8.79%, -28.73% and +17.45%, exceeding
the candidate's measured movement. The result therefore remains unconfirmed,
and the scratch-storage candidate was removed. Higher worker tiers and TLS
were not used to rescue a candidate without a valid first-tier noise gate.

Baseline SHA-256 was the M1 hash beginning `df8b070e`; candidate SHA-256 was
`d70768857d330b3fa4f27abe922a00cee522c8cff66a0d1df71b447b465748ee`.
Raw logs are in `/home/cnetmod-json-view-4-h2c-20261109` and
`/home/cnetmod-json-view-aa-4-h2c-20261109`.

All three candidates were reverted. Temporary test source, targets and JSON
scripts were removed. The reusable HTTP harness gained an alternate-binary
option with separate process lifecycles and balanced AB/BA/AB ordering, which
is recorded here so later calibration can distinguish historical AA ordering.

## Q3 — ACK ownership and allocation bounds, 2026-11-09

`decode_ack_frame()` copied its local range vector into a pair, and ordinary
`decode_frame()` copied it again into the frame variant. For a nonempty range
array, the ordinary ACK path therefore needed three vector allocations instead
of one. PATH_ACK already moved into its variant, but still inherited the first
copy. Both return boundaries now transfer ownership.

The decoder also reserved memory from the peer's range count before checking
whether the packet could contain those ranges. Each extra range requires at
least two bytes. The decoder now checks that lower bound before allocation,
using division to avoid multiplication overflow. Zero additional ranges skip
both the allocation preparation and the range loop. ECN values still use the
existing checked varint decoder.

The first candidate checked the allocation bound even for zero ranges. Its
long microbenchmark increased zero-range decode time from 8.02 to 10.64 ns.
That version was superseded by the explicit empty-range path.

The final comparison used Clang 23 Release, ThinLTO, mold and bundled mimalloc,
with one process pinned to guest CPU 0. Three alternating AB/BA/AB process
pairs each measured five samples of five million decodes per range count.
Both executables used identical benchmark source. Medians over 15 samples
per executable follow.

| Additional ACK ranges | Original ns/decode | Final ns/decode | Time change |
|---:|---:|---:|---:|
| 0 | 10.65 | 10.39 | -2.49% |
| 1 | 22.65 | 20.44 | -9.77% |
| 8 | 57.07 | 57.00 | -0.12% |
| 64 | 345.91 | 350.09 | +1.21% |

HTTP/3 throughput and leaderboard gains remain unmeasured in this experiment.
The 64-range timing is slightly worse in this run. Earlier same-host timing
variation prevents treating a one-percent movement as a confirmed regression
or improvement. Retention is based on removing two mandatory vector copies
and rejecting impossible allocation sizes. End-to-end performance remains
unconfirmed, and the target tracker receives no projected score increase.

All 175 tests passed across `test_quic_frame` (53), `test_quic_packet` (34),
`test_quic_loss_detection` (33), `test_http3_qpack` (23) and `test_http3_frame`
(32). Three new frame tests cover ACK/PATH_ACK counts of 2^62-1, truncated
range/ECN bytes, and 0/1/8/256 ranges followed by another frame. They verify
errors, range values and consumed length.
Both `cnetmod-httparena` and `cnetmod-httparena-h3` also rebuilt successfully
through their normal CMake targets after removal of the diagnostic targets.

Raw binaries, benchmark source, scripts and logs are retained under
`/home/cnetmod-ack-decode-20261109`. `long/` contains the superseded guard,
and `empty-fast/` contains the final comparison. Host power and proxy settings
stayed at their pre-run values. The decoder benchmark runs entirely in memory. Temporary adapter
CMake targets and host-side diagnostic files were removed after verification.

## Q4 — Literal header copies, 2026-11-09

QPACK decoded raw values and two kinds of raw names using `reserve()` followed
by a per-byte `push_back()` loop. The three sites now construct or assign the
string from the checked byte range. They cover literal field values, names in
field sections, and names inserted through the encoder stream. Existing size
checks precede the copies. Huffman decoding uses its existing path.

HPACK's raw-string encoder now appends the byte span with one vector insertion.
Huffman selection still runs first, so the encoded representation and its size
follow the existing choice. The production change adds no public API or cache.

A broader candidate also changed three QPACK name-encoding loops. Its first
local run had mixed results, including slower encoding with long values. Those
three edits were removed before the final comparison. A later control using
the original QPACK encoder source also varied substantially, so the earlier
slowdown cannot be attributed conclusively to the encoding edits.

### Local codec experiment

Both binaries used Clang 23 Release, bundled mimalloc, ThinLTO and mold. One
process ran at a time on guest CPU 0. AB/BA/AB process ordering supplied 15
samples per case, with 200,000 operations per sample. The input contained one
36-byte literal extension-header name and 0/16/128/1024 bytes of value. Values
used `0xff` bytes so the encoders selected raw strings. Tables were disabled.

The initial sink read only lengths. Its raw logs remain under `final/`, while
the broader candidate remains under `mixed/`. The final experiment under
`hash/` uses a non-inlined sink that hashes every name and value byte. All 180
paired sample checksums matched. The following medians come from that final
experiment.

| Value bytes | QPACK decode original ns | Final ns | Time change | HPACK encode original ns | Final ns | Time change |
|---:|---:|---:|---:|---:|---:|---:|
| 0 | 98.35 | 28.13 | -71.40% | 98.06 | 74.63 | -23.89% |
| 16 | 133.43 | 28.54 | -78.61% | 133.40 | 112.70 | -15.52% |
| 128 | 304.49 | 36.83 | -87.90% | 489.12 | 343.52 | -29.77% |
| 1024 | 1653.23 | 84.16 | -94.91% | 2722.88 | 2024.20 | -25.66% |

These measurements concern raw literal fields. Indexed fields and Huffman
values have different work. The unmodified QPACK encoder control moved from
-12.74% to +19.37% across sizes. That variation remains a limit on local timing
precision. Full HTTP throughput, CPU/request and leaderboard gains remain
unconfirmed, and the target tracker receives no projected score increase.

### Correctness and entry-point checks

- All 79 tests passed across HPACK (9), QPACK (25), HTTP/2 stream (13) and
  HTTP/3 frame (32).
- Four new tests verify exact HPACK/QPACK wire bytes, embedded zero/high bytes,
  empty values, SSO/length-prefix boundaries, 1024-byte names or values,
  dynamic-table insertion and truncated literal rejection.
- On an isolated Linux loopback namespace, h2c, H2 TLS and H3 each served
  10,000 requests at 4/8/16 workers. All 90,000 returned 2xx, with zero failed,
  errored or timed-out requests. Each run used 64 connections, 32 streams,
  four h2load threads and an extra 128-byte extension header. These are smoke
  checks, and their RPS is excluded from performance claims.
- The official HttpArena `validate-ws.py` passed 7/7 checks at each worker
  count. Six gRPC checks across plaintext/TLS and the same worker counts
  returned the expected framed sum and `grpc-status: 0`.
- Both ordinary adapter targets rebuilt successfully. `git diff --check` and
  `generate_agents.py --check` passed.

Raw binaries, source, scripts and logs are under
`/home/cnetmod-header-codec-20261109`. Traffic ran inside `unshare --net`, and
curl also used `--noproxy '*'`. Host power and proxy settings stayed at their
pre-run values. Temporary diagnostic targets and host source files were
removed after verification. Retain the three QPACK decode replacements and
the HPACK raw-string append in the local working tree.

## Q5 — H1 sampling tool and HTTPS method reuse, 2026-11-09

The official gcannon mixed templates ran inside an isolated Linux loopback
namespace. A same-binary four-worker calibration produced paired differences
of -0.95%, -7.92% and -3.11%, with a six-run range of 12.82%. Raw evidence is
under `/home/cnetmod-http1-profile-20261109-q5`.

The separate eight-worker CPU-clock capture collected 7,793 samples with none
lost. About 82.45% were in the kernel. TCP receive/send, ACK processing, skb
allocation/release and socket locks dominated that part of the capture.

The installed `perf` reported version 6.18.54.1 despite package ownership by
the installed 7.2.10 package. Its build options disabled both libelf and DWARF
unwinding. Consequently the initial userspace report split samples across raw
addresses. The locally cached official package was extracted into
`/home/benchmark-tools/perf-full`, leaving the system executable in place.
The complete executable successfully symbolized the existing capture. Main
executable self-sample shares included the H1 serving coroutine (1.98%), its
receive helper (1.01%), parser consume (0.90%), response reset (0.89%), header
serialization (0.71%), multishot receive (0.71%) and async_write (0.63%).

The calibration harness now accepts `PERF_BINARY`, records its build options,
and requires libelf plus DWARF unwinding when profiling is enabled. A negative
check rejected the incomplete executable before starting a server. A complete
positive run under `/home/cnetmod-http1-profile-20261109-q6` captured 7,932
samples with none lost and emitted symbolized output. That newer perf emitted
an unavailable `/proc/schedstat` metadata warning. The CPU-clock capture and
report succeeded, and this experiment makes no scheduler-statistics claim.

### Rejected HTTPS route candidate

The TLS H1 loop reparsed `parser.method()` during routing although the parser
already stored `method_enum()`. A candidate used the enum with the existing
string fallback. Both executables used Clang 23 Release, ThinLTO, mold and
bundled mimalloc. They ran from `/tmp`, serially inside a network namespace,
with a fixed server affinity of CPUs 0–15 and generator affinity of 16–31.
The official `json-tls-rotate.lua` drove wrk with eight threads and 4,096
connections. Each AB/BA/AB pair used a two-second warmup and six-second load.

| Workers | Paired throughput changes | Paired median | CPU/request median change |
|---:|---|---:|---:|
| 4 | -25.89%, +5.35%, -28.22% | -25.89% | +34.83% |
| 8 | +0.96%, +1.72%, +2.30% | +1.72% | -0.85% |
| 16 | +1.52%, +8.79%, +15.66% | +8.79% | -5.28% |

All loads completed without reported socket errors or non-2xx responses.
Six method/status/body comparisons and all seven JSON shapes matched between
executables. The four-worker result failed the retention gate, so the route
edit was removed. The large A/A variation also prevents attributing the
observed differences solely to a small method-parsing change. Raw binaries,
the script and every round are under `/home/cnetmod-h1-tls-routing-20261109`.

## Q6 — Buffered chunked response integrity and writes, 2026-11-09

### Reproduced protocol defect

Both H1 senders used `std::move(resp.body())` and then `set_body("")` before
serializing headers. `body()` returns a string_view, so moving it retained a
borrowed view. The setter could clear or release its storage and also installed
`Content-Length: 0` beside the selected `Transfer-Encoding: chunked`.

Two real-network regression tests failed on the original implementation. They
now pass on plaintext and TLS. Each test pipelines six buffered responses
covering owned/shared bodies of 12, 8,192 and 16,385 bytes, then a normal
Content-Length response on the same connection. The payloads include zero and
high bytes. The tests verify exact bodies, exclusive chunked framing and the
final response boundary.

The senders now retain response ownership and use the existing
`append_serialized_headers_to()` API. The HTTP Server skill documents the
borrowed-body lifetime and header-only entry point, and AGENTS.md was generated.

### Send consolidation experiment

The correct reference implementation retained three cancellable writes for
each plaintext chunk. The candidate assembles size, payload and CRLF into one
record and performs one cancellable `async_write_all()`, matching the existing
TLS framing strategy. Partial-write and cancellation handling stay in that
existing primitive. For a 16KiB buffered body, the sender makes four write-all
calls per response instead of eight, including headers and the terminator.

The diagnostic server used a shared 16KiB body with Content-Length removed.
Both comparison binaries included the ownership/header fix, so the performance
reference sent valid responses. An initial diagnostic listener omitted the
official adapter's TCP_NODELAY option and stalled near 11K req/s. That partial
run was stopped and archived under `nagle-limited/`. It is excluded from all
following comparisons. The listener was corrected before rebuilding both
executables.

The final runs used Clang 23 Release, ThinLTO, mold and bundled mimalloc, with
executables in `/tmp`. One load generator ran at a time inside `unshare --net`.
The server used CPUs 0–15, with fixed worker placement; wrk used CPUs 16–31,
eight threads and 512 connections. Every run had a one-second warmup, five-second
measurement and a separate server process. All decoded body checks passed,
and wrk reported no socket errors or non-2xx responses.

| Workers | First paired throughput changes | Median throughput change | Median CPU/request change |
|---:|---|---:|---:|
| 4 | +52.86%, +73.53%, +61.22% | +61.22% | -38.37% |
| 8 | +54.15%, +65.69%, -23.13% | +54.15% | -35.09% |
| 16 | +693.11%, +16.53%, +34.25% | +34.25% | -29.04% |

All rounds remain in the evidence. The negative eight-worker pair and the
99.7K/s sixteen-worker baseline outlier triggered independent reruns.

| Workers | Independent paired throughput changes | Median throughput change | Median CPU/request change |
|---:|---|---:|---:|
| 8 | +55.24%, +58.38%, +42.57% | +55.24% | -35.95% |
| 16 | +27.65%, +32.05%, +19.23% | +27.65% | -26.37% |

Latency and memory medians use the first four-worker set and the independent
eight/sixteen-worker sets. wrk supplied mean latency and p99. It did not supply
p99.9 in this run.

| Workers | Mean latency original → candidate | p99 original → candidate | Peak RSS original → candidate |
|---:|---|---|---|
| 4 | 4,170 → 2,590 us | 7,710 → 5,360 us | 61,740 → 61,856 KiB |
| 8 | 1,350 → 814.5 us | 2,850 → 2,020 us | 72,084 → 76,456 KiB |
| 16 | 548.24 → 356.87 us | 1,250 → 807 us | 105,192 → 108,884 KiB |

The record adds temporary storage while a chunk is being sent. The independent
eight-worker set increased median peak RSS about 4.3MiB. The initial set's
increase was about 6.2MiB. This memory cost is retained alongside the CPU and
latency reductions.

A separate strace check sent 100 sequential requests through one connection.
`io_uring_enter` calls fell from 904 to 504 (44.25%). Independent checks repeated
these counts. Trace timings are excluded from throughput comparisons.

### Regression and disposition

All 106 framework tests passed across SSE/streaming (15), response (30), parser
(30) and router (31). The separate stream-write executable passed partial-write,
backpressure, cancellation and closed-peer checks. The 4/8/16-worker h2c/H2 TLS/H3
smoke matrix served 90,000 successful requests, the official WebSocket checker
passed 21 checks, and all six plaintext/TLS gRPC checks passed.

Both normal adapters rebuilt successfully. Retain the body/framing fix and
plaintext chunk consolidation locally. These gains concern buffered chunked
responses; the ordinary HttpArena Content-Length profiles receive no projected
score increase from this experiment. Full leaderboard changes remain unmeasured.

Raw binaries, scripts, CPU/RSS/latency logs, failed-before and passed-after tests,
and syscall summaries are under `/home/cnetmod-chunked-response-20261109`.
`repeat8/` and `repeat16/` hold the independent comparisons. The scripts and
baseline are sufficient to reconstruct the correct three-write reference.
Temporary test targets and host diagnostic files were removed after verification.
Host power and proxy settings stayed at their pre-run values.

## 2026-11-27 — HTTP/1.1 request header materialization

With `942583a3` as the baseline, a Windows MSVC Release parser experiment
skipped parsing an empty Content-Length. It was reverted after the short GET,
POST, WebSocket handshake and fragmented request samples slowed by 5–11%.
Unpinned same-binary controls varied enough to preclude causal attribution.

A second candidate uses the existing heterogeneous `flat_map::try_emplace`
when materializing owning headers. A miss searches once and constructs the
owning strings, while a duplicate uses the original combined value path.
HTTP types, parser and router tests passed. On one fixed measurement thread,
the median paired latency changed by −14.69% for owning headers and −6.95%
for duplicate headers. The corresponding A/A changes were −2.58% and
−0.93%. Chunked and fragmented parser samples slowed by 1.69% and 1.75%.

The HTTP server comparison used Windows IOCP, `oha`, 64 persistent loopback
connections and three ordered pairs per row. The table shows median paired
changes in requests per second and server CPU time per request. The A/B run
served 38,790,305 successful requests with zero errors.

| Workers | Owning headers A/B RPS / CPU | Header view A/B RPS / CPU | Header view A/A RPS |
|---:|---:|---:|---:|
| 4 | +2.16% / −1.60% | −0.48% / +0.66% | +1.49% |
| 8 | +2.77% / −2.82% | −1.99% / +0.78% | −3.14% |
| 16 | +2.31% / −1.04% | −0.81% / −0.12% | −2.66% |

The Windows controls exceed the 1% regression threshold. The candidate
remains a local experiment pending the Ubuntu epoll and io_uring gates. Use
separate Release builds with `CNETMOD_HAS_IO_URING=OFF` for epoll and native
liburing detection for io_uring. Verify actual syscall use outside measured
rounds. Test the candidate against the same baseline within each backend.
Record backend-to-backend results separately from the code change.

The local WSL inventory contains Arch distributions only. The CLI stopped
responding, `wsl --shutdown` timed out, and the administrator restart left
`WslService` in `STOP_PENDING`. No Ubuntu samples were collected.

Raw scripts, binaries, per-run JSON and the candidate patch are archived at
`E:/json-mig-verify/http-header-materialization-pinned`. Earlier parser runs
are under `http-framing` and `http-header-materialization` in the same root.

### Ubuntu follow-up and io_uring profile

WSL recovered. Both backends were built sequentially in
`/home/cnetmod-ubuntu-http/build`, using the existing Ubuntu 24.04.5 image,
Clang 23.1.4, libc++, ThinLTO, mimalloc and Linux 6.18.54.1 WSL2. The
io_uring build used Ubuntu's liburing 2.5. Process file descriptors verified
the selected backend. The build directory was reused across all variants.

The owning-header candidate regressed 2.75% on epoll at 4 workers and 2.57%
on io_uring at 8 workers. Server CPU time per request rose 2.73% and 2.56%,
respectively. Same-binary throughput controls differed by +0.03% and −0.02%
in those rows. The candidate was reverted. The remaining backend comparison
was stopped when work returned to optimizing io_uring.

At 8 workers, `perf cpu-clock` sampled HTTP and WebSocket churn with zero
lost samples. The largest sample location was `_raw_spin_unlock_irqrestore`
(25.42% and 28.11%), with the HTTP stack predominantly under the TCP
receive/wakeup path. IRQ-disabled intervals can accumulate at IRQ restore,
so these shares do not measure spinlock instruction cost. WebSocket also
showed allocation samples, including `aligned_alloc` in receive coroutine
paths. The next candidate starts the private WebSocket receive buffer empty.
Complete plaintext frames can use provided buffers and skip a private 1 KiB
allocation. Existing `prepare()` calls still allocate storage for pending
bytes, fragmented frames and single-shot reads. No reactor flags changed.

The existing WebSocket frame test passed in Release. The experiment uses
the same two binaries across 4/8/16 workers, compares only io_uring, and
includes same-binary controls. Frozen executables, raw logs and compressed
profiles are under `/home/cnetmod-ubuntu-http/results`.

The HttpArena WebSocket validator passed all 21 cases across the three
worker counts. Short-connection load completed 27 scored samples with no
reported connect, read or timeout errors. Throughput and CPU per response
are the medians of the paired percentage changes.

| Workers | Candidate throughput | Candidate CPU/response | Baseline A/A throughput |
|---:|---:|---:|---:|
| 4 | −6.68% | +5.17% | −9.57% |
| 8 | −7.94% | +8.35% | −14.06% |
| 16 | −27.22% | +37.41% | −18.45% |

The baseline variance makes these point estimates unsuitable as the effect
of the allocation change. At 16 workers, the candidate nevertheless fell
below both baseline measurements in every block. The change was reverted.
The related ordinary-WebSocket and HTTP churn screens were stopped after
that decision. No part of this experiment was integrated or scored on the
leaderboard.

## 2026-11-27 — Request-path review and HTTP/2 multiplexing

The review followed accept, I/O submission, protocol dispatch, handler
execution, response write, and connection retirement. The highest-value
change was an architectural difference between HTTP/2 request shapes.

| Path | Observed structure | Decision |
|---|---|---|
| Accept and io_uring | Workers own their acceptor and reactor. Each admitted connection still schedules a task and can wake that same worker. | Measure per-accept batch notifications before changing dispatch fairness. |
| HTTP/1.1 | The cleartext entry reads into an 8 KiB protocol-detection buffer, then feeds the initial bytes into parser-owned storage. | Keep the fragmented HTTP/2 preface contract and move ownership only if the entire receive flow can share it. Prior initial-buffer experiments regressed. |
| HTTP/2 | HEADERS with END_STREAM avoid persistent stream allocation, including requests whose handlers later suspend. Those async handlers were awaited in the connection reader. Requests with buffered DATA already had a child-task path. | Schedule detached async requests as connection-owned children. Keep completed synchronous requests on their existing inline path. |
| HTTP/3 and QUIC | Sharded UDP ingress processes datagrams in batches. A complete synchronous request can run inline; asynchronous or incomplete streams are handed to a connection-owned task. | Preserve the current owner and batch boundaries. |
| WebSocket | HTTP upgrade hands buffered bytes to the connection, and provided receive buffers survive until their borrowed writes complete. | Treat HTTP-to-WebSocket handoff and receive retirement as one lifecycle when changing them. |
| Gateway | The proxy already leases an upstream connection and transfers response ownership. Connection acquisition and the upstream exchange have distinct deadlines. | Fix downstream multiplexing first. Measure lease wait and upstream service time separately before merging those stages. |

HTTP/2 now records stream state only when an async header-only child needs
it, bounds those children by the advertised stream limit, and releases a
slot when the child unwinds. The response writer checks that the stream is
still open before emitting streaming headers. HPACK encoding now runs in
the same critical section as frame enqueue so another stream cannot publish
dependent headers first. All reader exits settle connection-owned tasks.

The existing python-h2 interop suite sends a delayed stream and a fast
stream on the same connection. The same test fixture is compiled for
baseline and candidate. The baseline completes stream 1 before stream 3;
the candidate completes stream 3 before stream 1.

Ubuntu 24.04.5 on WSL2, Clang 23.1.4 Release with ThinLTO and io_uring.
Three rotated A/B/A blocks per row. The delayed test used 16 connections,
32 streams per connection and 4,096 requests per sample with a 10 ms handler
wait. The synchronous profile used 256 connections and 32 streams per
connection with a one-second warmup and four measured seconds.

| Workers | Delayed RPS, baseline → candidate | Sync throughput A/B | Sync throughput A/A |
|---:|---:|---:|---:|
| 4 | 1,580 → 46,369 | +4.70% | +4.01% |
| 8 | 1,581 → 46,652 | −4.55% | −14.19% |
| 16 | 1,583 → 46,829 | −7.16% | +3.18% |

The delayed result approaches the configured concurrency ceiling. Its
same-binary control differed by at most 0.10% across the three row medians.
The synchronous results are paired medians, with substantial variation
between control runs. The 8- and 16-worker rows do not clear the acceptance
gate. This is a verified multiplexing improvement and a local candidate.
No release or leaderboard change is inferred. All 54 measured runs reported
zero failed, errored or timed-out requests. HTTP/1.1 mixed short connections,
WebSocket short connections and the seven-case WebSocket validator passed
the focused 8-worker smoke checks. H3 and the Gateway stack were reviewed in
source and were outside this measurement.

The only build directory was `/home/cnetmod-ubuntu-http/build` (223 MiB at
the end of the run). Final logs and checksums are in its sibling `results`
directory under `h2-verified`.

### Acceptance decision

The maintainer accepted the measured `h2-fast` tradeoff for this change.
An asynchronous handler waiting on one stream should let other streams
on the same connection proceed. The regression test and delayed workload
verify that behavior. The table retains the synchronous results and their
controls. At four workers the absolute medians were 5,356,984 and 5,112,272
req/s. The reported +4.70% is the median of the three within-block changes,
while the same-binary control moved +4.01%. Treat that row as inconclusive
for a synchronous throughput gain.

Keep the multiplexing change locally. This decision applies to its measured
`h2-fast` tradeoff. The existing acceptance criteria still apply to other
changes and profiles.

## 2026-11-09 H4 — HTTP/1 header SIMD evaluation

### Conditions and correctness

The source baseline is `1852b45d`. Reuse the Clang 23.1.3 Release build with
`x86-64-v3`, ThinLTO, mold and mimalloc. Binaries execute from
`/tmp/cnetmod-header-scan-20261109` on WSL's native filesystem. Only one load
generator runs at a time. An isolated network namespace keeps loopback traffic
away from the host proxy. Server masks are CPUs 0–3, 0–7 and 0–15 for 4/8/16
workers; generator CPUs are 16–31. Host power settings are untouched.

The request parser previously searched for CRLF and then searched the header
line for its first colon. Candidates share a vector load between these searches.
They preserve existing header validation, whitespace handling, lone-CR handling,
message ownership and framing. Incomplete lines need no colon result, so the
tail search is skipped until CRLF exists. Loads are bounded by received bytes.

Add three regression tests covering header lengths 1–130, all two-part input
splits, varying request-line alignment, a missing colon followed by a valid
header, additional colons in values, lone CR bytes and pipelined requests.
The first candidate passed parser (33), response (30), router (31) and SSE (15)
tests. Later candidates rerun the expanded parser tests before measurement.

### Rejected per-line AVX2 candidate

The existing complete-parser benchmark alternates 8 headers with 24-byte values
and 32 headers with 72-byte values. Each parse case runs 400,000 iterations.
Three paired processes alternate baseline/candidate order on CPU 0. Median
paired elapsed-time changes were -17.03% for complete parsing, -2.56% for
31-byte fragments and -17.83% for a reused parser with indexed lookups.
All result checksums matched.

The official mixed GET/Content-Length POST/chunked POST templates use 512
connections, 16 generator threads and 8-second measured intervals following
warmup. Three paired rounds produced the following throughput changes.

| Workers | Pair 1 | Pair 2 | Pair 3 | Paired median |
|---:|---:|---:|---:|---:|
| 4 | -0.07% | -1.76% | +3.19% | -0.07% |
| 8 | -14.30% | -3.55% | -1.56% | -3.55% |
| 16 | -2.40% | -24.78% | -5.60% | -5.60% |

Reject this candidate under the cross-worker gate. The local parsing benefit
does not establish an end-to-end benefit. Large process-to-process variation
also prevents attributing the full regression magnitude to AVX2.

### Rejected per-line 128-bit candidate

Keep the same `x86-64-v3` compiler contract and change only the scanner to SSE2
intrinsics. The measured file has no `-mno-avx2` override. Local paired medians
were -8.98% complete parsing, +0.27% fragmented parsing and -10.23% reused
parsing time. Mixed-request throughput medians were +0.49%, -0.84% and +2.94%
at 4/8/16 workers.

The independent eight-worker repeat failed the gate. All three pairs were
-34.80%, -62.83% and -1.80%, with a six-process range of 169%. Binary hashes
matched the first comparison. Preserve these samples and reject the candidate;
the magnitude cannot be treated as a stable ISA effect.

The official seven-target JSON/TLS rotation used wrk with 4,096 connections,
eight generator threads, two seconds warmup and six measured seconds.
Three-pair throughput medians were +22.97%, +2.43% and +3.52% at 4/8/16 workers,
with CPU/request medians -18.72%, -2.46% and -3.41%. These observations cannot
override the failed mixed-request repeat. Every measured wrk run had no socket
errors or non-success response reports.

### Block bitmap candidate

Per-line vector scans can repeatedly load bytes belonging to following headers.
The third candidate retains CR/colon masks for a whole vector block across
header lines. Its state lives only inside one `consume()` call and borrows the
stable parser input. Subsequent receives build a fresh scanner. This candidate
uses AVX2 under the existing compiler contract, SSE2 on baseline x86 and the
existing generic searches elsewhere. Boundary and fragmentation tests pass.
Its end-to-end measurements follow.

| Workers | Mixed-request RPS median | JSON/TLS RPS median | JSON/TLS CPU/request median |
|---:|---:|---:|---:|
| 4 | -0.19% | -6.82% | +7.29% |
| 8 | +0.50% | +4.47% | -4.17% |
| 16 | +3.20% | +5.77% | -3.71% |

The four-worker TLS pairs were -6.82%, +24.68% and -48.09%. The eight-worker
mixed-request pairs were +0.50%, -1.36% and +45.56%. Preserve the complete
matrix, including these large deviations. Reject the block candidate because
it also failed the cross-profile gate. All three explicit SIMD implementations
were removed. No CPU target option, ISA requirement or leaderboard projection
was added. This closes H4 as a rejected experiment.

Raw scripts, immutable binaries, source snapshots, checksums, test output and
all measurement rounds are in `/home/cnetmod-header-scan-20261109`. Directories
`first`, `avx2`, `sse2`, `http1`, `http1-sse2`, `http1-sse2-repeat8` and `tls`
retain the superseded comparisons without filtering out slow rounds.
The `block`, `http1-block`, `tls-block` and `sources` directories hold the third
candidate. Each SIMD candidate passed its boundary tests before timing.

## 2026-11-09 H5 — Incremental request/response line scanning

### Implementation and regression coverage

During H4 review, incomplete request lines and header lines were found to scan
their complete retained prefix on every receive. A long field arriving in small
fragments therefore repeatedly searches the same bytes. The response parser
has the same behavior for status lines and headers.

Add one scan offset to each parser and a shared implementation-only CRLF
helper. After an incomplete search, keep the final byte as overlap for a split
CRLF. After finding a complete line, clear the offset. Message reset clears it
as well. The offset is relative to the unread line, so response-buffer
compaction preserves it. Keep the existing libc search and CPU target contract.
Each receive searches newly appended bytes plus at most one previous byte.

Two more regression tests cover bytewise long request/status lines, long
headers, reset during an incomplete line and response compaction with a partly
scanned header. Empty receives are included. The expanded parser suite has 35
tests. Public method signatures and header/body ownership are unchanged.
Each parser gains one `std::size_t` field.

### Rejected measurement and corrected build

The first extended benchmark comparison produced identical binary hashes.
Restoring source with `Copy-Item` had retained an older timestamp, so Ninja did
not rebuild the candidate. This was an A/A comparison and all its numbers are
excluded. Its logs are retained in `invalid-aa`.

Refresh the implementation and module-interface timestamps, rebuild both the
library and consumers, and verify distinct hashes before the corrected run.
The extended baseline benchmark hash is
`b1927e6d13e73022cf43b814496b5c80a5820aa011b3ad8228207ba696b7cf48`.
The corrected candidate benchmark hash is
`4789f0f559437dd439330fca8cd41935031ba42ba759c40823eb72de7a825402`.
The baseline includes the same extended benchmark source with the original
parser implementation.

### Local parsing measurements

Use the same H4 compiler, allocator, CPU mask and alternating process order.
The long-header benchmark has one 8KiB extension value and 2,048 requests per
fragment size. Every request must complete and preserve the full field value.
All expected checksums match.

| Fragment bytes | Baseline ns/request, rounds 1/2/3 | Candidate ns/request, rounds 1/2/3 |
|---:|---|---|
| 1 | 218010 / 219327 / 218440 | 62853 / 62953 / 62086 |
| 31 | 7255 / 7310 / 7319 | 2213 / 2205 / 2187 |
| 4096 | 299 / 302 / 362 | 245 / 249 / 245 |

The one-byte fragment case improves about 71% in all three pairs. The 31-byte
case improves about 70%. These measurements concern a long, fragmented header;
they do not predict HttpArena's ordinary request throughput. Existing short
field benchmark paired medians are about -3.7% complete parsing time, +0.75%
for 31-byte fragments and +0.90% reused parsing time.

The raw directory is `/home/cnetmod-header-scan-20261109`. The `incremental`
directory contains the valid local comparison. Network comparisons, final
correctness checks and disposition follow below.

### End-to-end comparisons and compact cursor

The first cursor implementation failed the retention gate despite its
fragmented-header improvement. A second version stores a bounded `uint16_t`
cursor beside the parser's trailing flags. A compile-time check constrains
`max_header_size` to the cursor's range, and oversized incomplete inputs clamp
the saved offset before returning the existing header-limit error.

A separate layout check compares the original class declarations to the new
classes under the same standard library. Both versions measure 400 bytes for
the request parser and 144 bytes for the response parser on this x64 build.
The compact implementation therefore adds no parser-object storage here.
This is a layout observation, without a claim that layout caused earlier
timing differences.

| Cursor version | Workers | Mixed-request RPS median | JSON/TLS RPS median |
|---|---:|---:|---:|
| size_t | 4 | -0.01% | +11.02% |
| size_t | 8 | -2.86% | +2.45% |
| size_t | 16 | -1.56% | -7.06% |
| Compact uint16_t | 4 | -3.43% | -10.47% |
| Compact uint16_t | 8 | +6.43% | +5.69% |
| Compact uint16_t | 16 | -3.12% | -10.59% |

Each table entry includes all three paired rounds. The raw process variation
is large. For example, compact-cursor four-worker TLS pairs are +59.21%,
-24.11% and -10.47%. These numbers describe the observed comparisons and
cannot establish that the cursor caused changes of this magnitude.
Both cursor implementations nevertheless failed the declared retention gate.

Remove both implementations and restore the original parser source and module
interface. This closes H5 as a rejected experiment. Retain the five added
regression tests, the extended long-header benchmark and these records.
H4/H5 produce no retained framework speedup or projected leaderboard change.
The raw source snapshots and candidate binaries remain available for review.

The compact benchmark hash is
`875bee120194c7ad6f1d639e860eb1366a2c5f8905c2fe0df4840a7ee1c80632`.
Directories `http1-incremental`, `tls-incremental`, `packed`, `http1-packed` and
`tls-packed` retain the two complete network comparisons. The final benchmark
exit check requires the exact expected checksum for every long-header case.

### Final restoration checks

After restoring the original implementation, rebuild the normal adapters and
all focused test executables. All 111 tests pass across parser (35), response
(30), router (31) and SSE (15). The stream-write executable passes its
partial-write, backpressure, cancellation and closed-peer checks. The extended
benchmark also completes with every expected long-header checksum.

The restored adapters pass the 4/8/16-worker h2c, H2 TLS and H3 smoke matrix
with 90,000 successful requests, 21 official WebSocket checks and six gRPC
plaintext/TLS checks. These are correctness checks on the restored code.
They are not performance results for a retained candidate.

The gcannon comparisons save CPU/request and latency output, with system
memory snapshots rather than per-process RSS. The wrk comparisons also save
process RSS and p99; wrk does not provide p99.9 here. No rejected experiment
is treated as a complete release performance report.

Temporary adapter CMake additions are removed after testing. Normal adapter
configuration is restored. Skill guidance now requires cross-profile parser
checks, explicit A/A labeling and verification that the intended source was
rebuilt. Regenerate `AGENTS.md` and pass its synchronization check. No changes
from H4/H5 were committed or pushed.

The restored normal server matches the original baseline byte for byte. Both
hash to `45333cab1622ab6409dfe4106046d6b6c1329542630ad4d2fe3a3da828772bec`.

## 2026-11-16 J4 — JSON short-string encoding

### Source and measured hotspot

Continue in the existing performance worktree at `1852b45d`, matching the
source tree on remote develop. Preserve all uncommitted H4/H5 records and
tests. The main checkout contains unrelated work on another branch.

The adapter remains pinned to HttpArena `2802675ec6a52cb256fd4c6e47f2869e31ecfe04`.
On 2026-11-16, upstream HEAD is
`35e43f2278dee562a6c8f4418cc3be9eb9b313fd`. The dataset, JSON-H2C URI list,
JSON/TLS rotation and first gzip request have identical Git blob hashes in
both revisions.

An initial floating-point hypothesis was excluded after reading the adapter's
DTOs and official dataset. Prices, totals and ratings use integers here.
The JSON-H2C profile recorded 9,552 cpu-clock samples with none lost. The
largest userspace leaf was `json::detail::append_string`, at 13.56% self CPU.
The complete perf tool has ELF and DWARF support. Hardware instruction events
are unavailable in this WSL kernel.

### Candidate and boundary checks

For ordinary ASCII strings up to 16 bytes, combine validation and copying with
fixed-width, bounded loads and overlapping tail words. The writer advances
only after validation succeeds. Longer values validate before a bulk copy.
Escaping and UTF-8 rejection continue through the existing implementation.
The change is private to `src/utils/json/json.cpp`, with no ISA selection,
new public API or per-thread cache.

Two earlier local candidates were removed before network measurement. The
first added a stable 1.39% cost to the nine-byte UTF-8 microbenchmark. Removing
the extra entry branch resolved that case, but copying prefixes speculatively
for long strings increased the 64-byte escaped/UTF-8 cases. Limit the fused
copy to short strings to avoid that extra work.

The final local candidate passes ten writer tests and five template tests.
New coverage compares every byte value at every position for lengths 1–32
against `nlohmann::json::dump()`, including matching rejection errors. A Linux
guarded-page test exercises lengths 0–65 at both boundaries of the accessible
page. Existing randomized Unicode and escaping checks also pass.

The full-content-hash microbenchmark serializes 32 strings per request. Its
three alternating baseline/candidate runs show ordinary-string elapsed-time
changes of -38.37%, -30.80%, -20.50% and -19.86% at lengths 2, 5, 9 and 13.
All 18 length/content medians remain below 1% regression. The long-string
measurements stay close to their baseline and are not claimed as gains.

### Network method and first completed comparison

Use Clang 23.1.3 Release, x86-64-v3, ThinLTO, mold and mimalloc. Execute from
`/tmp/cnetmod-json-strings-20261116` in an isolated Linux network namespace.
Server masks use the first 4/8/16 vCPUs; generators use CPUs 16–31. No power
or proxy settings are changed. Only one generator runs at a time.

First save the ordinary same-binary paired calibration. The comparisons then
use three balanced four-run blocks, ABBA / BAAB / ABBA. Each process receives
one second of warmup and four measured seconds. A/A assigns both labels to
the same original executable. A/B checks that the binaries differ before
starting. Compare the two A and two B measurements within each block, retain
every block and record CPU/request, RSS and available latency/error output.
Every process also compares all seven response bodies to the original.

The first completed four-worker JSON-H2C A/A block changes are +0.67%, +3.55%
and -3.13%. The corresponding A/B blocks are +5.97%, +13.87% and +10.67%,
with a throughput median +10.67% and CPU/request median -9.39%. All requests
succeed and response bytes match. These are local observations; the control
samples are not a statistical confidence bound or a published score.

Profiling and initial calibration are under
`/home/cnetmod-json-floats-20261116`. The implemented string experiment, source
snapshots, immutable binaries, full-content microbenchmarks, boundary tests,
balanced runs and reporting scripts are under
`/home/cnetmod-json-strings-20261116`. Further completed checks and disposition
are appended below.

### Completed initial network matrix

Each entry below is the median of three balanced four-process blocks, with
two runs per label. CPU changes use server CPU seconds divided by completed
requests. A/A is the same original executable under both labels; its largest
absolute block movement is diagnostic variation, not a confidence interval.

| Profile / driver | Workers | A/A median RPS | Largest absolute A/A block | A/B median RPS | A/B median CPU/request |
|---|---:|---:|---:|---:|---:|
| JSON-H2C / h2load | 4 | +0.67% | 3.55% | +10.67% | -9.39% |
| JSON-H2C / h2load | 8 | +2.20% | 7.57% | +6.37% | -5.89% |
| JSON-H2C / h2load | 16 | -3.05% | 6.89% | +3.80% | -3.90% |
| JSON/TLS / official wrk Lua rotation | 4 | -14.43% | 21.10% | +18.29% | -15.80% |
| JSON/TLS / official wrk Lua rotation | 8 | +0.20% | 12.93% | -0.96% | +1.35% |
| JSON/TLS / official wrk Lua rotation | 16 | +2.45% | 16.14% | -5.31% | +1.74% |
| Compressed JSON / corrected gcannon | 4 | -2.45% | 5.91% | -2.58% | +2.80% |
| Compressed JSON / corrected gcannon | 8 | +4.75% | 5.74% | +2.71% | -2.61% |
| Compressed JSON / corrected gcannon | 16 | -1.31% | 11.76% | +4.28% | -4.26% |

All nine JSON-H2C A/B blocks improve, but the eight-/sixteen-worker changes
overlap the observed control variation. Four-worker H2C has the clearest
separation in this sample. The TLS and compression rows do not establish a
cross-profile pass; retain their unfavorable rows as well as the favorable
ones. No figure here updates a published score or projected rank.

### Compression driver diagnosis

The unmodified gcannon executable at `11c802b` reports read errors against the
original server too. One original-server run completed 625,239 responses with
12 read errors. Instrumented traces show an old CQE byte count paired with
buffer contents already replaced by a shorter response. liburing's
`io_uring_buf_ring_add()` indexes `tail + buf_offset`; gcannon's single-buffer
return advances the tail and also increments the relative offset. Fix only
that return offset to zero in a separate local driver copy. Leave its batch
initialization unchanged. The first diagnostic rerun completes 640,203
responses with no errors, and all 72 processes of the corrected compression
matrix complete without read errors or unexpected status codes.

The framework's own `io_uring_buffer_ring::release()` already uses offset
zero. Do not change the server to compensate for the driver's overwritten
buffers. Preserve the failed original runs and identify the corrected driver
in every report. The raw templates offer `gzip, br`; these runs negotiate
Brotli, and the per-process oracle now uses that exact offer and checks `br`.
The earlier gzip-only oracle and errored driver runs are diagnostic records,
not accepted performance results.

### Correctness gates completed on the candidate

The Release build passes 126 tests: writer 10, template 5, parser 35,
response 30, router 31 and SSE 15. Stream-write checks also pass partial
writes, backpressure, cancellation and closed peers. The writer test's
independent scalar oracle uses `write_document(document, true)`, through the
framework facade. Compact document serialization shares the optimized writer
and is not an independent oracle. The JSON abstraction check passes.

At 4/8/16 workers the h2c, H2 TLS and H3 matrix completes 90,000 successful
requests; all 21 official WebSocket checks and six gRPC/TLS checks pass.
The candidate server's SHA-256 is
`c2914baee0a7477840ab918e9138a90bf33f543ff6dce7065dfe213f65f678f2`;
the original is
`45333cab1622ab6409dfe4106046d6b6c1329542630ad4d2fe3a3da828772bec`.
The rebuilt server matches the immutable candidate used in the comparisons.

### Additional diagnosis and final disposition

To separate TLS connection establishment from the measured interval, an
additional diagnostic uses h2load in HTTP/1.1 mode with 4,096 clients, eight
driver threads, the same seven URI cases, two seconds of connection warmup and
six measured seconds. Server CPU is sampled from the first main-phase marker
through driver completion. Phase timestamps are retained; completed intervals
span about six seconds. This changes the load generator, so it is not a
replacement for the official wrk profile.

At four workers its A/A throughput median is +10.49%, with a largest control
block of +24.93%; its A/B median is -13.56%. At eight workers the completed A/A
median is +3.92%, with a largest block of +9.83%. Sixteen-worker A/A has two
completed blocks (-1.90% and +5.27%) when diagnostics are stopped. No
eight-/sixteen-worker A/B median is available. Preserve the unfinished row as
interrupted, not as a server failure. An earlier harness assertion counted
only seven end markers because h2load's concurrent stdout interleaved text;
that attempt is archived under `invalid-tls-marker-accounting` and excluded
from CPU comparisons. No framework code was changed for it.

These controls do not support a one-percent network decision. Nevertheless,
the existing acceptance contract rejects a candidate whose related-profile
medians exceed that regression threshold; uncertainty does not turn it into
a pass. **Reject J4 and restore `src/utils/json/json.cpp` to `1852b45d`.**
Keep the independent oracle and guard-page tests. Stop further load after the
decision, including the queued compression and official-TLS repeats. Do not
select favorable repetitions or advance a projected rank. The candidate
source and binaries remain archived for review.

An independent blocking-socket reader then verifies 7,000 Brotli responses
from each immutable binary across alternating short and long JSON bodies:
exact Content-Length, exact encoded body and no trailing bytes. All 14,000
responses pass. This corroborates the driver diagnosis without using its
provided buffers or HTTP parser.

The additional Gateway smoke uses the existing nginx HTTP/3 image with a
small local configuration, a real HTTP/1.1 upstream, HTTP/2 TLS and HTTP/3
frontends, and the stable compression cache enabled. At each of 4/8/16 backend
workers, all seven compressed bodies match the direct backend; 10,000 H2 and
10,000 H3 requests succeed (60,000 total). This is a correctness smoke, not the
official scored Gateway load. The first harness attempt mounted a read-only
configuration that the image's worker-tuning entrypoint tried to rewrite;
invoke nginx directly with the matching explicit worker count instead. Also
stop the proxy before replacing its backend so test teardown does not create
upstream-close errors. Retain initial harness diagnostics separately. The
final run has two expected early readiness probes before the backend starts;
the measured request logs have no failures or unexpected statuses.

Temporary diagnostic processes and the nginx container are stopped. Restore
the adapter's original CMake file byte for byte, touch its timestamp and
regenerate its normal targets. Rebuild and rerun the focused suites against
the restored production implementation before closing the worktree check.
No commit, merge, push or official issue/comment is performed in this task.

Closure check: the restored production implementation passes the same 126
tests and stream-write checks. Its rebuilt server SHA-256 is exactly the
original `45333cab1622ab6409dfe4106046d6b6c1329542630ad4d2fe3a3da828772bec`.
The original adapter CMake file has no Git diff, its temporary backup is
removed, and normal server/H3 targets regenerate and build successfully.
`generate_agents.py --check`, `check_json_boundary.py` and `git diff --check`
pass. No benchmark process or test proxy container remains. J4 is closed;
the production JSON implementation has no retained change.

## 2026-11-16 D1 — HTTP/2 asynchronous handler ownership

### Evidence and candidate boundary

After closing J4, inspect the other leaves in the existing 9,552-sample
JSON-H2C profile. Compression middleware callable clone and destruction appear
as separate CPU leaves (0.86% and 0.59%), alongside allocator work. The adapter
captures the compression middleware in its asynchronous JSON route. Reading
`router::match()` confirms that it copies both registered callables into the
owning result. H1 and the H2 synchronous adapter already use the internal
borrowed result.

Change only the H2 asynchronous adapter to use `match_borrowed()` and small
`std::cref` wrappers. The registered handler remains owned by the router. Route
registration must finish before serving, as already required for H1. Preserve
the public owning `router::match()` API, route parameters, metadata, body-stream
limits, fallback handlers and middleware execution. No new public API,
configuration switch, request cache or response shortcut is introduced.

Extend the existing H2 server exercise with a handler holding a large copy
observer, both with and without middleware. Reset its observer after route
registration. The handler suspends via `post_awaitable`, then verifies endpoint
metadata is still available. Both cases complete with zero handler copies.
The Release suites pass 124 tests: H2 stream 13, router 31, parser 35,
response 30 and SSE 15. The stream suite also covers shutdown with pending
reads/writes and protocol flow-control behavior.

### Measurement setup

Use the same Clang 23.1.3 Release, x86-64-v3, ThinLTO, mold and mimalloc
configuration. Only one generator runs; execute immutable binaries from
`/tmp/cnetmod-h2-dispatch-20261116` in an isolated loopback network namespace.
Use 4/8/16 server workers on CPU prefixes and generators on CPUs 16–31.
Start with the official seven-case JSON-H2C URI list, 256 connections, 32
streams, eight h2load threads, one warmup second and four measured seconds.
Use ABBA / BAAB / ABBA blocks, saving all three blocks and matching A/A
controls, response bytes, CPU/request, RSS and driver errors.

Original SHA-256:
`45333cab1622ab6409dfe4106046d6b6c1329542630ad4d2fe3a3da828772bec`.
Candidate SHA-256:
`de170568af2d110b8cce2db378e7977067774837bab91784d8ca10ea0b5f2feb`.
Sources, scripts, focused logs and raw measurements are archived under
`/home/cnetmod-h2-dispatch-20261116`. The disposition is recorded below after
the performance gates; the copy-count result alone is not a throughput claim.

### Initial 256-connection result and expanded gate

| Workers | A/A median RPS | Largest absolute A/A block | A/B median RPS | A/B median CPU/request |
|---:|---:|---:|---:|---:|
| 4 | -0.54% | 2.85% | +3.38% | -3.45% |
| 8 | -3.81% | 5.96% | +4.61% | -4.68% |
| 16 | +0.61% | 7.92% | +1.78% | -1.93% |

All three worker medians improve, but the eight-/sixteen-worker gains overlap
control variation. Save them as local observations, not a published gain.
The 256-connection JSON exercise is diagnostic: the official JSON-H2C rows
use 1,024 and 4,096 connections. It does not replace either official row.

The expanded matrix therefore starts with those two connection counts, then
the static-H2 rows at 256/1,024 and baseline H2 TLS/cleartext controls. For
each case, use three single-pair rounds ordered AB / BA / AB at every worker
count, plus matching same-binary controls, the unchanged four-second duration
and one-second warmup. These are separate samples from the initial four-run
blocks; do not pool them. Static checks additionally compare all 20 identity
response bodies. Stop the candidate if any completed related-profile RPS
median regresses beyond the retention threshold. Keep every attempted row.

### Reject the wrapper variant; remove the wrapper itself

The completed 1,024-connection A/B medians are -2.20%, +2.12% and -5.44%
at 4/8/16 workers. CPU/request changes are +2.25%, -2.26% and +5.20%.
The sixteen-worker A/B blocks are all negative (-5.44%, -2.13%, -5.89%).
Reject this variant and stop the expanded queue before starting another
profile. Its favorable 256-connection diagnostic does not overrule this gate.
Controls remain noisy, so do not claim that wrapper overhead explains the
whole difference.

Inspection confirms that the temporary `std::function` reference wrappers
still introduce type-erased call/cleanup machinery. A second candidate
removes these wrappers too: the H2 adapter holds direct pointers to registered
handlers and owns a fallback function only for unmatched requests. The private
`execute_chain()` takes a `const handler_fn&`, since it invokes rather than
reassigns the handler. H1 callers remain valid without adapters. Public module
APIs and class layout remain unchanged.

Keep the first variant's source and executable under `v1/`; retain all its raw
logs at the original experiment root. Measure the direct-pointer candidate
separately under `/home/cnetmod-h2-dispatch-direct-20261116`, starting with the
1,024-connection gate. Its baseline is explicitly the original
`45333cab...772bec`, not the rejected wrapper executable. Verify the full hash
before every matrix. No compiler or performance process runs concurrently.

The direct-pointer variant passes the same 124 focused tests, including the
renamed synchronous/asynchronous dispatch exercise and both zero-copy-count
cases. Its executable hash is
`68b05cd71baff3e1e112d6a8873e23e03ca12fd734cdfdc6bba5df5abc024035`.
The original remains `45333cab...772bec`; assert that full original hash in
the new runner before using it as a baseline.

For this variant use the original balanced four-run blocks, ABBA / BAAB /
ABBA, starting directly at 1,024 connections. The first variant's shorter
three single-pair sequence has two AB pairs and one BA pair. Its sixteen-worker
A/A rows favor whichever process ran first, so that sequence does not cancel
within-pair drift. Keep its measurements and rejection, but do not use those
negative medians to infer the exact cost of a reference wrapper. The new
matrix has equal first/last exposure within every block and is reported
separately. Run an A/A control for its primary gate; if that gate passes,
expand A/B to 4,096 JSON connections, static-H2 at 256/1,024, and the H2
TLS/cleartext baseline controls. No additional same-binary precision is
claimed for profiles without their own A/A run.

### Direct-pointer primary gate completed

| Workers | A/A median RPS | Largest absolute A/A block | A/B median RPS | A/B median CPU/request |
|---:|---:|---:|---:|---:|
| 4 | +0.02% | 3.36% | +6.13% | -5.92% |
| 8 | +1.97% | 4.44% | +0.32% | -0.31% |
| 16 | -2.48% | 9.98% | +1.42% | -1.37% |

All 1,024-connection worker medians pass the initial regression gate. The
four-worker A/B blocks are +2.77%, +6.13% and +9.16%. Eight-/sixteen-worker
changes overlap the controls, so they do not establish a precise throughput
gain. All attempted requests succeed and the seven response bodies match.
The runner now proceeds to the related profiles; this is not yet a retention
decision or a new official score.

### D1 final disposition — reject both variants

The direct-pointer 4,096-connection worker medians are +3.32%, +0.50% and
-2.30%; CPU/request changes are -2.47%, -0.58% and -1.33%. The sixteen-worker
blocks are -3.72%, +3.92% and -2.30%. CPU/request improves in the median,
but throughput fails the regression gate, so reject the candidate and stop
before static/baseline expansion. Do not turn the lower CPU cost into a claim
of higher throughput or apply a favorable low-concurrency result to all rows.

Restore both server source files and the candidate-specific H2 copy-count
exercise. Their snapshots remain in `source/` under the direct variant's
experiment directory. The initial variant and direct-pointer variant retain
separate original/candidate hashes, scripts and complete attempted matrices.
No runtime optimization from D1 remains in the working tree. A future retry
must first account for the 4,096-connection response scheduling/transport
cost; do not repeat handler-copy changes on copy-count evidence alone.

The next sampled user leaf is integer emission: `append_integer` is 3.37%
self CPU and libc++'s base-10 formatter is 4.14%. Field-name encoding is
already cached once per type, HPACK already has a reusable-output overload,
and core already provides byte buffers. Do not add another key cache,
encoder framework or buffer class. First check whether an ordinary inline
hint on the existing integer template removes calls without altering the
formatting algorithm. Use independent full-content checks and small,
negative, medium, wide and mixed integer samples before any network test.

## 2026-11-16 J5 — Ordinary integer inline hint rejected

Compare the original JSON module with a single `inline` keyword added to
`append_integer`. Use the public writer, 64 signed integers or eight records
with eight numeric fields, and an unsigned-64 maximum-value case. Verify the
complete output against the independent pretty document backend (the numeric
inputs and single-letter keys contain no whitespace), then hash every output
byte for 200,000 iterations. Pin one process at a time to CPU 0. Save three
alternating process pairs plus matching A/A pairs for every input class.

| Input | A/A median time change | A/B median time change |
|---|---:|---:|
| Small positive | +0.22% | +0.15% |
| Negative | +1.43% | +1.20% |
| Medium | -0.45% | -0.42% |
| Signed extremes | +2.14% | -0.81% |
| Mixed | +0.72% | +0.88% |
| Numeric DTO records | -3.70% | -2.74% |
| Unsigned maximum values | -3.72% | -0.05% |

The sampled signed-64 emitter remains out of line at address `0x3a220` with
size `0x1a4` in both benchmark executables. The unsigned specialization loses
its standalone symbol, but its whole-output timing stays near unchanged.
The apparent DTO gain overlaps the larger A/A movement. Reject the hint,
restore the module interface, and do not spend a network matrix on this result.
All output/checksum comparisons pass. The benchmark and data are archived
under `/home/cnetmod-json-integer-inline-20261116`; the temporary adapter
CMake modification and backup are removed.

The next output-buffer check follows actual caller stacks rather than the
flat symbol alone: 414 of 9,552 samples are byte-vector insert leaves; 389
have `session::queue_response_data` as their caller and 25 have
`session::queue_response`. These are the append-only frame-output path.
The installed libc++ implements C++23 `append_range()` with a dedicated
append path, distinct from general-position `insert()`. Check that existing
standard capability before adding any custom buffer or allocator.

## 2026-11-16 B1 — Append-only frame operation rejected

Replace the two `queue_frame()` insertions and the borrowed-frame header
insertion with C++23 `append_range()`. The Release build passes 133 focused
tests (H2 stream 13, HPACK 9, router 31, parser 35, response 30, SSE 15) and
the stream-write checks. Source and raw data are retained under
`/home/cnetmod-h2-append-range-20261116`.

The first local cleartext baseline diagnostic has A/B throughput medians
-1.40%, +0.14% and +5.30% at 4/8/16 workers, with CPU/request changes
+1.39%, +0.11% and -3.41%. The sixteen-worker result contains a +71.82%
block outlier. Reject the candidate under the four-worker regression gate,
restore `session.cpp`, and stop further candidate profiles. Do not count this
as a new framework gain or retain it just for modern syntax.

### Correct the local baseline shape and quantify generator capacity

Re-reading the pinned official `scripts/lib/tools/h2load.sh` shows that H2
baseline uses 100 streams and `a=1&b=1`; static-H2 offers
`br;q=1, gzip;q=0.8`. The earlier baseline diagnostic used 32 streams and
`a=13&b=42`; planned identity static checks would also not match that offer.
Keep those existing diagnostics and their negative results, but do not label
them equivalent to the official profiles. The JSON-H2C URI cases and its
32-stream setting were already correct.

A running snapshot shows the eight-thread generator near 766% CPU while the
sixteen-worker server is near 644%. Confirm this with an unchanged original
server, official baseline shape, fixed 16-worker/16-generator-CPU masks and
three balanced four-process blocks comparing eight versus sixteen generator
threads. The generator-only throughput changes are +31.67%, +32.54% and
+41.26%, median +32.54%. This is test capacity, not a framework optimization.
Median generator/server CPU percentages are 772.6%/727.6% at eight driver
threads and 1519.2%/1159.6% at sixteen. The generator remains close to its CPU
budget, so this local setup does not establish the server's sixteen-worker
peak. Reversing the two CPU masks gives median 1474.7%/1211.0%; it does not
remove the ceiling. Do not infer host P/E-core identities from WSL CPU indices.
No power settings are changed.

The capacity checks live at `/home/cnetmod-h2-loadgen-headroom-20261116`.
Every run records the complete driver command, process CPU seconds, wall time,
server CPU and status. Use sixteen generator threads on the reserved sixteen
CPUs for subsequent local tests, preserve those counters, and mark any ceiling
instead of attributing client fluctuations to framework code. A shared
mimalloc library was built from the vendored source for a possible diagnostic,
but was not preloaded or used; h2load retains its original jemalloc linkage.

## 2026-11-16 J6 — Use the existing lazy JSON range capability

The next adapter hot path clears a `std::array<item_view, 50>` and fills a
prefix before every JSON serialization. The framework already implements
`Sequence` using `std::ranges::input_range`; no new codec API is required.
A local const-callable projection can produce each DTO value only when the
existing writer consumes it. Keep the response DTO and field descriptors,
source dataset, multiplier calculation and per-request encoding unchanged.
Avoid thread-local mutable scratch and response caching. Validate both the
temporary element lifetime and the dataset bound before network measurements.

### J6 result — reject the lazy DTO candidate under the TLS gate

Worktree: `E:/github/cnetmod-httparena-gap-closure`, HEAD `1852b45d`.
Adapter: `E:/github/HttpArena-cnetmod-current`, HEAD `2802675ec6` plus the
pre-existing compression-cache and gateway edits. Preserve those edits.
Raw commands, server source snapshots, driver CPU counters, bodies and results:
`/home/cnetmod-json-lazy-range-20261116`; immutable executables:
`/tmp/cnetmod-json-lazy-range-20261116`.
Original SHA256: `45333cab1622ab6409dfe4106046d6b6c1329542630ad4d2fe3a3da828772bec`.
Candidate SHA256: `8b2f180311cca2a71a0f05d8bb1231fd410a3b6f429f152a7fb8ac4bbecc06d8`.

Clang 23 Release, x86-64-v3, ThinLTO, mimalloc; isolated loopback namespace;
server CPUs are the first 4/8/16 of 0–15, driver CPUs 16–31. Never compile
while measuring. H2C uses the official seven JSON URI cases, 32 streams and
16 generator threads. Each row has three balanced four-process blocks
ABBA/BAAB/ABBA, one second warm-up and four seconds measurement. TLS uses
the pinned official rotating Lua with 4096 connections and eight wrk threads.
These are local comparisons, not a new official result or ranking.

| Profile | Workers | RPS median | CPU/request median | RPS block range |
|---|---:|---:|---:|---:|
| JSON-H2C, 1024 connections | 4 | +2.30% | -1.68% | -1.41% to +2.34% |
| JSON-H2C, 1024 connections | 8 | +0.97% | -1.18% | +0.94% to +6.20% |
| JSON-H2C, 1024 connections | 16 | +4.17% | -4.00% | -2.89% to +9.81% |
| JSON-H2C, 4096 connections | 4 | +0.08% | -0.17% | -7.06% to +10.83% |
| JSON/TLS, 4096 connections | 4 | -2.17% | +0.74% | -4.67% to +2.97% |

All seven response bodies match the old binary at every process startup.
No reported failed, errored or timed-out H2 requests; no wrk socket/non-2xx
errors. One original-binary timed H2 run records one more 2xx header than
completed responses, with zero errors; retain both counters and use completed
responses for CPU/request. The reporter now identifies that boundary instead
of treating the extra 2xx header as an HTTP failure. Memory and the latency
statistics exposed by each tool remain in raw files; these tools do not supply
every percentile required for an official run, so do not invent them.

Disassembly reduces json_response stack reservation from 0x14f8 to 0x108
bytes. Nevertheless reject the implementation: TLS exceeds the 1% regression
gate, and larger-connection results do not establish a reliable gain. Restore
the adapter byte-for-byte from the pre-experiment backup. Do not run the rest
of the rejected candidate's matrix or count its favorable H2 rows as retained
gains. The framework runtime sources remain unchanged by J6.

Correction to the initial bounds note: main() requires dataset.size() == 50.
The existing public startup therefore prevents the alleged array overflow.
Three private 100-item fixture attempts exit at that explicit gate; strace
shows the file was opened and read. They did not demonstrate a JSON parse
failure. Keep these failed exploratory logs and the correction rather than
silently treating startup as a successful >50-item test. The new writer test
covers a const lazy range of 100 DTO prvalues, source changes between writes,
write/write_to/document agreement, and an empty range without changing the
adapter's dataset contract.

### Final source and correctness check

Clang 23 Release builds both normal adapter executables and the two temporary
JSON test targets. JSON writer 11/11 and asynchronous JSON template 5/5 pass,
including the new lazy-range test and earlier guarded-page/string oracles.
After restoring server.cpp, the rebuilt normal adapter SHA256 is exactly
`45333cab1622ab6409dfe4106046d6b6c1329542630ad4d2fe3a3da828772bec`, matching
the immutable pre-experiment binary. This verifies that no J6 runtime code
remains. Restore the adapter CMakeLists byte-for-byte and regenerate normal
targets; retain no temporary harness in the repository. JSON boundary and
AGENTS generation checks pass. No commit or push is performed this round.

Normal adapter targets rebuilt successfully after CMake restoration (exit 0).

## 2026-11-16 A1 — io_uring kernel submission architecture

### Baseline topology and sample

The established Reactor attempts `COOP_TASKRUN` by default, switches an owner
thread to `SINGLE_ISSUER | DEFER_TASKRUN`, and attempts ring-descriptor
registration. Pre-run initialization, environment switches, or kernel rejection
select fallbacks. The paths do not use SQPOLL. IOPOLL cannot cover stream
sockets and was excluded. Per-ring actual flags were not logged.

An official-shaped H1 mixed GET/POST run used 16 workers, the corrected
gcannon raw rotation, 4096 connections, 16 generator threads, isolated
loopback, server CPUs 0-15 and generator CPUs 16-31. It completed 36,261,629
responses in 10.00 seconds at 3.63M req/s with no reported failures. A
task-clock sample captured 155,698 samples with no lost events. The largest
leaf classes are kernel wake and TCP work (`_raw_spin_unlock_irqrestore`
5.97%, `tcp_ack` 2.66%, `skb_release_data` 2.44% and
`__inet_lookup_established` 2.08%). The largest userspace symbols are the
HTTP/1 connection coroutine (1.94% and 1.07%), parser consume (1.04%) and
response reset (0.91%). This places the remaining H1 ceiling mainly below the
application layer.

Raw profile:
`/home/cnetmod-h1-profile-20261116/h1.data`.

### SQPOLL layouts

The first candidate enabled `IORING_SETUP_SQPOLL` per ring. Four workers and
their poller threads were restricted to four CPUs: the baseline delivered
485.42K req/s and the ring-fd-disabled SQPOLL variant delivered 115.30K req/s.
Five `iou-sqp-*` threads were visible for the four-worker topology, and the
SQPOLL log recorded 13,965 reconnects. This rejects the layout, but is not a
complete interleaved experiment and does not isolate CPU competition. The
process CPU counter also omits the independent kernel polling threads.

The next candidate used the documented shared model: one broker ring with
SQPOLL, then `IORING_SETUP_SQPOLL | IORING_SETUP_ATTACH_WQ` for each worker
ring. I also tested plain attached setup without CQSIZE, eager ring creation,
registered-ring disablement, four-worker and one-worker layouts, and full
4096-connection H1 load. Every sustained run reached SIGSEGV. GDB observed the
crash in `io_uring_submit()`, `io_uring_context::ensure_ring()`, and
`io_uring_context::run_one_impl()`. A one-worker run still crashed, so multiple
user workers are not required. The illegal access was not decoded, so SQPOLL,
coroutine frames, user-data, ring lifetime, and integration state remain
possible causes.

The host is Linux 6.18.54.1-microsoft-standard-WSL2 with liburing 2.15. This
result does not establish that SQPOLL fails on bare-metal Linux. It only shows
that this integration has not passed local correctness validation. Restore
both io_uring source files byte-for-byte; the normal binary again hashes to
`45333cab1622ab6409dfe4106046d6b6c1329542630ad4d2fe3a3da828772bec`.

Any retry starts with an ASAN/debug localization, actual per-ring flags, poller
CPU accounting, and complete variant snapshots. Process sharding with one ring
per process or shared ATTACH_WQ on bare metal are candidate experiments, not
verified fixes. Protocol, cancellation, shutdown and repeated-process tests
must pass before performance collection.

### Receive buffer ring size

The shared receive service provides 256 blocks of 8192 bytes per event loop.
A temporary `CNETMOD_IOURING_RECV_BUFFERS` selector tested 1024 blocks on the
same binary and official-shaped H1 load. The four-worker block changes were
-14.0%, +10.5%, and +10.4%. Server CPU stayed near 383%, driver CPU stayed
between 350% and 371%, and the first block changed direction. Do not retain
the larger ring on this evidence. Raw rounds:
`/home/cnetmod-recv-buffer-ring-20261116/h1`.

The candidate environment selector was removed and both receive and io_uring
sources were restored before the final rebuild. Low-water, ENOBUFS and requeue
counters were not captured, and no same-binary A/A was run; RSS stability alone
does not disprove a memory or receive-pressure effect.

## 2026-11-16 A1 follow-up — decoded receive lifetime failure

This entry supersedes the earlier attribution to WSL, CPU competition or
shared SQPOLL. Runtime experiments use an independent native source snapshot
at `/home/cnetmod-sqpoll-investigation-20261116/source`; the maintained checkout
has no SQPOLL/broker/ASAN/trace implementation added. No parallel load or build
runs during a measurement, and no power/proxy settings are changed.

### Evidence chain

1. Archived shared-poller executable SHA256 `cacb41cef5bb571025fc199d7dfde1a911b48983332c13d5995497f640db810a`
   reproduces at `run_one_impl+1713`, an indirect `call *%rcx`.
   RCX is `0x657079542d746e65`, bytes from Content-Type. Operation storage
   contains an HTTP response, not a valid completion callback.
2. Fresh Clang 23 ASAN builds independently reproduce an invalid operation
   state read during completion dispatch. A diagnostic adds active-operation
   tracking and receiver lifetime checks, without changing the maintained API.
3. The first invalid transition is logged directly:
   `cancel SQ full ... active=true ready=256 space=0`, immediately followed by
   `destroying active recv` for the same address. The old async_stop returns
   no_buffer_space without retiring the receive; callers can then free state
   still referenced by a later kernel CQE. This explains the decoded load crash.
4. A deterministic regression fills an ordinary, non-SQPOLL SQ with NOPs after
   starting a live receive. The old stop fails; the test explicitly drains and
   joins before reporting failure, so it does not itself leave a live receiver
   dangling. The repair passes eight consecutive full-SQ stop/join cycles.

The corrected archived reproduction is `archived-reproduce-valid.gdb.log`.
The earlier `archived-reproduce` command used unsupported combined gcannon
arguments and stopped on timeout SIGINT, not SIGSEGV; it is not crash evidence.
Do not silently reuse that exploratory core as a valid reproduction.

### Immutable primary variants

`proof-before/` and `proof-after/` each retain server binary, recv implementation,
io_uring implementation/interface, adapter source, CMakeLists, CMakeCache,
settings, exact run script, SHA256SUMS and raw output. This fills the traceability
gap for these new runs; it does not reconstruct missing historical variants.

- Before binary: `d299f4aae0b67568cb14d8e53535290d02bbb45f3fbaf96e6d80b3eb3aa12f6b`.
- After binary (initial queued repair): `aa289106e612d52bc0c9b1d29b4b50515c9fdcfb281f62698bdd07dfe8c07821`.
- Actual per-ring flags: `0x10022` (SQPOLL, ATTACH_WQ, liburing NO_SQARRAY);
  features `0x3ffff`, descriptor registration false.
- Four server workers on CPUs 0–3, driver on 16–31; corrected official mixed
  GET/Content-Length/chunked templates, 4096 connections, 16 driver threads.
- The before run aborts on active receiver destruction. The repaired ten-second
  run survives, with no ASAN/operation-lifetime report, but records one read
  error and 965560 reconnects. This is NOT a successful performance run and
  does not qualify SQPOLL for production. No poller CPU comparison is claimed.

These observations establish this specific lifetime bug, not the cause of
all earlier unarchived startup crashes. One-worker reproduction still includes
kernel polling concurrency and cannot exclude lifecycle errors.

### Final implementation and normal path

The first minimal repair put every cancellation through enqueue_cancel.
It enlarged the stop frame from 152 to 168 bytes and changed submission policy.
Do not retain it as an optimization. Preserve the original direct cancellation
and batch flush when an SQE is available; only the SQ-full branch awaits a
private out-of-line coroutine holding the existing uring_cancel_request.
The public stop still joins cancellation acknowledgement and terminal receive.
No new retry facility, public API, lock or SQPOLL switch is introduced.

The final stop frame requests 136 bytes (original 152) in Clang 23 Release,
x86-64-v3, ThinLTO. These are requested frame sizes, not allocator usable size,
RSS savings or throughput gains. The helper allocates its own frame only on
SQ exhaustion. Final normal binary:
`9858690edc497f7b3fbae2a5901029d92d9e109e722bbe4b67fdecb779442493`.
Its source/test/binary snapshots are `recv-final-v2.cpp`,
`test-stream-write-final.cpp`, `server-final-v2` under the investigation root.

### Correctness and local performance boundary

Release protocol suites pass: parser 35, response 30, router 31, H2 stream 13,
HPACK 9, SSE 15 (133 tests). Stream-write checks pass, including partial writes,
backpressure, cancellation, closed peer, terminal receiver lifetime and the
new eight-cycle full-SQ test. The final deterministic test also passes ASAN.
No eight/sixteen-worker throughput result is available for this repair.

Native `/tmp` executables use the unchanged official adapter, mimalloc,
Clang 23 Release and the corrected gcannon. Three balanced ABBA/BAAB/ABBA
four-process blocks use four-second measurements after one-second warm-up;
server four CPUs, driver 16–31. Profiles use official mixed raw templates,
4096 connections, and ten messages/requests per connection for the churn rows.
Each process preserves command, driver CPU, server CPU/request, memory, latency,
status and errors. No reported network errors in these default-reactor rows.

| Variant/profile, 4 workers | RPS paired median | CPU/request paired median |
|---|---:|---:|
| Initial always-queued repair, H1 | -10.35% | +11.72% |
| Original binary A/A, H1 | -0.45% | +0.64% |
| Final repair, H1 | -0.90% | +1.22% |
| Final repair, H1 ten requests/connection | -3.26% | +3.17% |
| Final repair, WS ten frames/connection | -1.14% | +0.56% |

A/A blocks range from -2.55% to +14.15%, so the local environment cannot prove
one-percent equivalence. Preserve the adverse rows; do not claim no regression,
attribute every adverse sample to code, or count the smaller frame as a network
gain. The correctness repair remains isolated; optional SQPOLL and buffer-ring
performance candidates are not enabled, and leaderboard projections stay put.
Raw results: `performance/`, `results.txt`, `performance.sh`, `report.py`.

### Additional setup audit

In installed liburing 2.15, IORING_REGISTER_RING_FDS is an enum constant, not a
preprocessor macro. The existing #ifdef therefore omits registration in the
local baseline; its binary does not even contain the registration environment
key. Previous statements that it was enabled or that disabling it fixed an
initialization crash are not established for this source/build. An actual
feature enablement would need a declaration/link probe and owner-thread
registration/unregistration validation. This repair does not enable that
separate path. Likewise, kernel-heavy loopback samples do not prove application
batching/copying cannot reduce kernel work.

No commit or push. Temporary adapter test targets are removed after validation;
normal build configuration and pre-existing adapter edits are preserved.

Final normal H1/H3 targets rebuilt successfully after exact CMake restoration (exit 0);
normal H1 SHA256 still matches final v2 above. No temporary CMake target remains.
AGENTS generation, JSON abstraction boundary and git diff whitespace checks pass.

## 2026-11-16 M3 — close-path gate reopened

User requires HTTP short connections and WebSocket regressions to be resolved,
variation investigated first, and complete 4/8/16-worker comparisons before any
submission. No commit/push is authorized. Artifacts are isolated under
/home/cnetmod-close-path-validation-20261116; executables run in native /tmp.

Baseline SHA256 45333cab1622ab6409dfe4106046d6b6c1329542630ad4d2fe3a3da828772bec;
previous repair 9858690edc497f7b3fbae2a5901029d92d9e109e722bbe4b67fdecb779442493.
The current cold helper candidate is 30a8cddcbd82fe7c927aa8df8b7d651e804a9cec5d1704e1d5c12e4f00128206.
Requested stop-frame size is 160 bytes in this candidate, compared with the
original 152 and prior repair 136; do not claim that as a memory reduction.

Read-only checks found idle WSL user processes, ample RAM/disk, no proxy route
in the isolated namespace. The host's existing narrow ephemeral range is not
changed; a fresh namespace starts with the ordinary 32768–60999 range. The old
harness enabled only loopback and omitted scripts/lib/system.sh's MTU 1500,
backlog 65535 and wider port settings. New trials set the official network
values inside each namespace, reserving the renamed 18080/18082 endpoints.
These setup differences are real, but TCP counters do not show retransmits,
listen drops or time-wait exhaustion in the four initial controls, so they
are not declared the sole cause of throughput variation.

Fixed-work scalar CPU reference, per-thread runtime/runqueue wait, migration
counts, TCP/procstat counters and driver/monitor CPU are captured per run.
Four unchanged-server HTTP short-connection controls range 325.3K–377.8K RPS.
Driver threads migrate roughly 7800–11000 times; server workers remain pinned.
An independently named driver copy adds only an explicit optional worker
CPU affinity setting. It preserves the prior receive-buffer correction.
Three balanced pin/unpin blocks show migrations nearly disappear while large
RPS differences remain. Reject the claim that migration alone explains it.
This driver is diagnostic only; the formal matrix retains the original
corrected driver and records its binary hash.

An unchanged persistent process, pinned diagnostic driver, ASLR disabled for
both processes, and canonical loopback still ranges 307.3K–325.0K RPS over
six six-second samples. This narrows the fresh-process spread but does not
establish one-percent precision. Windows counters are read only: no power,
priority or affinity settings on the host are changed. One later unchanged
WS baseline drops from about 319K to 143K while host busy time rises from
about 49% to 94%; this is correlation, not a decoded cause. Preserve that
unfavorable baseline and do not call the corresponding +39% block a code gain.

SQPOLL source audit: liburing documents io_uring_sq_ready() as unconsumed
entries in SQPOLL mode. Existing pending_sqes_ bookkeeping and the reactor's
pending==0 wait condition can treat published-but-unconsumed entries as
submission work, causing unnecessary CQ polling under pressure. This is an
adaptation concern, not a measured explanation of every historical regression.
liburing's official io_uring_setup manual also explicitly recommends evaluating
SQPOLL per application rather than treating it as an automatic speed switch:
https://github.com/axboe/liburing/blob/master/man/io_uring_setup.2
No SQPOLL code or changed pending-counter semantics are enabled in this repair.

The full cold-candidate matrix uses ABBA/BAAB/ABBA, four process runs per block,
4096 connections, original GET/POST rotation or WS echo with quota ten, one
second warm-up and ten-second measurements, at 4/8/16 server workers with
16 driver threads. All samples, statuses, available percentiles, reconnects,
CPU, memory and source/binary hashes remain under matrix/. The candidate is
frozen until the matrix completes; there is no simultaneous compilation/load.

### M3 frozen cold candidate: complete rejection matrix

The completed 72-run matrix compares baseline 45333cab with cold candidate
30a8cddc. Three balanced blocks per profile/tier, ten seconds measured after
one second warm-up, with one generator and no concurrent build. Every sample
passed response/error validation. Paired block medians:

| Profile | Workers | RPS change | Server CPU/request change | Gate |
|---|---:|---:|---:|---|
| HTTP ten requests/connection | 4 | -3.19% | +3.08% | reject |
| HTTP ten requests/connection | 8 | -0.32% | +0.33% | pass |
| HTTP ten requests/connection | 16 | +0.29% | -0.20% | pass |
| WS ten frames/connection | 4 | +8.71% | -6.70% | contaminated uplift |
| WS ten frames/connection | 8 | +3.61% | -2.81% | pass numerically |
| WS ten frames/connection | 16 | +0.33% | -0.10% | pass |

Reject this candidate overall. The four-worker WS +39.46% individual block
contains an unchanged baseline slowdown; do not count it as a framework gain.
Raw data: /home/cnetmod-close-path-validation-20261116/matrix/.

### M3 guided inactive-stop candidate

Uprobes on the immutable cold binary recorded 234,307 async_stop calls during
the four-worker mixed short-connection diagnostic. All observed active=false
at entry; zero calls entered cancel_receive_under_pressure. This establishes
that the fallback was not executing in that sample, rather than proving all
profiles can skip cancellation. Probe overhead makes this diagnostic only.
Private closepath trace events were removed after recording; event data and
script output are preserved under the independent artifact root's probe/.

Split the public lazy coroutine from private stop_active(). An already
terminal receiver now needs a 128-byte frame, compared with 152 in the old
binary and 160 in the rejected cold candidate. The compiler otherwise merges
the child into a 272-byte outer frame, so stop_active is explicitly noinline.
Active receivers still wait for cancellation acknowledgement and the terminal
CQE. Calling async_stop() must not inspect active state before the task is
awaited. The saturation regression now constructs the stop task while the
receiver is inactive, starts reception, fills SQ, then awaits the earlier task.

Clang 23 Release passed parser 35, response 30, router 31, H2 stream 13,
HPACK 9 and SSE 15; the stream-write integration checks and the updated
ASAN regression also passed. ASAN uses the independent diagnostic snapshot
and is not used for throughput. Production H1/H3 binaries built successfully.
Frozen candidate f1a871ef070e7dd6a057ae54bba3b05f916031d11df584993fc2c565f8fbcd2d
is /tmp/cnetmod-close-path-validation-20261116/server-thin.

The new 4/8/16-worker matrix is stored separately in matrix-thin/ and retains
the same canonical namespace settings, driver, duration and balanced order.
Its result supersedes neither the failed cold matrix nor the archived baseline.
Do not claim performance acceptance before all tiers finish.
### M3 thin-stop matrix rejected; caller cleanup simplified

The complete thin-stop matrix passed HTTP churn at 4/8/16 workers with paired
median RPS -0.28%/+0.07%/+0.53%, but WS churn was +0.69%/-4.01%/+1.92%.
CPU/request for WS eight workers increased 4.12%. Therefore reject the split
coroutine overall; do not integrate it or count its smaller outer frame as a
network gain. All 72 samples and their unfavorable blocks remain in matrix-thin/.

A follow-up diagnostic on that same immutable binary traced 838,161 WS stop
calls, all inactive at entry, with no SQ-full helper calls. Although splitting
can add an active child allocation, the trace does not support attributing
this measured WS regression to execution of that child. Correct the earlier
hypothesis rather than presenting it as a decoded performance cause.

A separate 25,600-NOP SQPOLL accounting check used one ring/poller on CPU 0.
Every one of 200 submissions had published-but-unconsumed entries while the
userspace unpublished count was zero; max sq_ready=128, CQE errors=0,
actual flags=0x10006/features=0x3ffff. This demonstrates the bookkeeping mismatch
behind the reactor's potential unnecessary polling. It does not measure HTTP
throughput, justify enabling SQPOLL, or establish it as the crash cause. The
lifetime repair remains the independently reproduced memory-safety fix.

Next candidate retains the previous single-coroutine cancellation repair and
removes the extra stop_recv coroutine from HTTP. EOF and parser/read failures
return through the existing outer serve_connection join/catch boundary, which
joins the receiver once. Before resetting a receiver for fallback, and before
transferring a socket to an upgraded protocol, join immediately as before.
An upgraded connection has already reset its receiver, so final cleanup makes
no empty stop task. No public API, new state observer, or changed task laziness
is introduced. Its frozen measurements will be stored separately in matrix-join/.
Join-once validation before measurement: Release parser/response/router/H2
stream/HPACK/SSE all passed again (133), as did stream-write and the lazy-task
full-SQ ASAN regression. The independently rebuilt ASAN server also completed
five-second HTTP and WS churn checks at four workers/512 connections with no
reported read/connect/timeout or sanitizer failures. These are correctness
checks, not throughput comparisons. gcannon's warm-up resets can leave a few
pre-reset in-flight requests reflected only in response counters; no read-error
counter was reported. Do not interpret small sent/received boundary differences
as duplicate server responses without checking that driver reset boundary.

Immutable Release candidate:
732824ce09aa7c9349f07045a16b59878fefa32c6b894d0cf782957ef4358046,
/tmp/cnetmod-close-path-validation-20261116/server-join-once.
The matched source snapshots include recv-join-once.cpp and
http-server-join-once.cpp. Matrix commands, hashes and every raw round are kept
under /home/cnetmod-close-path-validation-20261116; no benchmark overlaps a build.
### M3 join-once rejected by related profiles

The completed short-connection matrix passed its throughput/CPU gates:

| Profile | Workers | RPS | Server CPU/request | p99 | Peak RSS |
|---|---:|---:|---:|---:|---:|
| HTTP churn | 4 | +4.95% | -4.79% | +1.66% | +3.25% |
| HTTP churn | 8 | +4.02% | -4.01% | -3.45% | -0.67% |
| HTTP churn | 16 | +2.07% | -1.95% | -4.80% | -0.26% |
| WS churn | 4 | +1.34% | -1.61% | -1.40% | +1.64% |
| WS churn | 8 | +0.60% | -0.70% | -0.92% | -0.90% |
| WS churn | 16 | -0.37% | -0.45% | +10.73% | +1.08% |

This does not establish that every metric improved. In particular retain the
sixteen-worker WS tail increase; individual old p99s span 7.23–9.65 ms and new
ones 8.18–10.40 ms. It is not silently waived as noise.

The related screen used eight seconds and three AB/BA/AB pairs, not the full
balanced four-process blocks of the churn matrix. Four-worker persistent HTTP,
HTTP pipelining and ordinary WS measured -1.65%/-4.17%/-4.81%, with CPU/request
+1.81%/+4.51%/+4.93%. This blocks acceptance regardless of the positive churn
rows. Stop the related runner at its own process group (859535); partial
WS-pipeline data remain marked incomplete and do not count as completed rows.
Do not rename the screen a completed 4/8/16 related gate. No commit/push.
The join-once HTTP source has been reverted; its binary/source/raw rounds stay
archived. Hardware cycles/instructions counters are unavailable in this WSL
kernel (perf reports cycles unsupported), so no IPC/cache-miss claim is made.

### M3 minimal caller edit, unified related gate

Keep the original stop_recv coroutine and all error/fallback/upgrade joins.
Remove only the duplicate stop on the EOF return, whose outer coroutine still
joins; guard the final call when the receiver was already removed by upgrade.
This retains the original coroutine hierarchy and lambda naming instead of
changing every nested lambda by deleting the first closure. Disassembly shows
join-once changed the receive_more resume from 0x9ec to 0x582 bytes and its
parent symbols/locations; those sizes do not prove the cause of its regression.

Candidate SHA256 5d0e1e95e05706e4c6c97c871cdab1b83cb2a8cd3df20f5e62b20087e5224f7c,
/tmp/cnetmod-close-path-validation-20261116/server-minimal. The receiver retains
the previously validated v2 cancellation repair. Matching HTTP source is
http-server-minimal.cpp. No public API or stopped-state observer is added.

All six related profiles now use the same ABBA/BAAB/ABBA order at every
4/8/16-worker tier, with eight-second measurements: persistent HTTP, HTTP
pipelining, ordinary WS, WS pipelining, HTTP churn, WS churn. Each completed
profile is checked immediately: RPS below -1% or CPU/request above +1% stops
this candidate; no successful profile can offset another failed profile.
Only one loader is active and no compilation occurs during measurement.
Raw results are isolated in matrix-minimal/. Earlier rejected sources and
all unfavorable results are retained, not pooled into this candidate's score.
### M3 minimal edit rejected; exact rebuild and scheduler controls

The minimal caller edit failed the first complete balanced profile: persistent
HTTP four workers RPS -2.44%, CPU/request +1.50%. Its blocks were -3.51%,
+7.81%, -2.44%; p99 -7.32%, RSS +8.91%. The matrix's automatic gate stopped
before starting another profile. Revert both caller edits. No later worker
comparison is claimed for this rejected revision.

Rebuild the original and v2 repair sequentially in the same worktree and native
build cache, preserving adapter source/CMake/cache snapshots. The results match
the original immutable binaries byte for byte: baseline 45333cab...772bec,
v2 9858690e...492493. CMakeCache baseline/fixed compare identical. This excludes
a stale or mismatched old baseline; the original measurements remain valid as
observations, not as one-percent equivalence proofs. WSL git cannot resolve this
Windows worktree's gitdir; the restore was performed with Windows Git. The
repair was restored even on script exit. Proof files: rebuilt-proof/.

Detailed same-binary A/A uses the rebuilt original for every label, four
server workers, twelve runs each for 16 and eight driver threads, six seconds,
ABBA/BAAB/ABBA, interleaving driver tiers by block. With 16 driver threads its
paired blocks are +4.98%/-3.99%/-0.66%, absolute 500.4K–557.1K. Eight driver
threads give +0.66%/+5.60%/+1.75%, absolute 581.5K–683.5K. Changing the generator
therefore changes both delivered workload and throughput; do not count that
as a framework optimization or use the faster tier to claim an official score.
Formal comparisons retain the original sixteen-thread corrected generator.

Added user/system ticks and minor/major faults to a diagnostic-only copy of
the existing monitor. Server user CPU/request is about 1.17–1.52 us in these
controls; system CPU/request ranges 4.46–6.65 us. Major faults are zero; minor
faults are only 4–47 per million responses. They cannot explain several-percent
loss by large paging costs. /proc/sys/kernel/sched_schedstats is unavailable
and schedstat wait is zero, so its zeros are not evidence of zero runqueue wait.
Read-only Hyper-V and Windows CPU counters were captured for all controls.
Weighted host performance correlates with RPS in the eight-driver diagnostic
(r=0.922), but the sixteen-driver correlation is only 0.348. Contention readouts
are zero. This is association, not proof that host frequency or contention is
the sole cause. Power, priorities, host affinity and host networking are unchanged.
Raw sources, samples and the clock mapping are in scheduler-aa/ and clock-offset.txt.

### M3 CPU sampling and an existing batching control

Six-second baseline and v2 persistent-HTTP captures use cpu-clock (hardware
cycles/instructions are unsupported), no lost samples, four server workers,
sixteen driver threads. Their roughly 451K/499K diagnostic throughputs are not
an accepted speed comparison. Stack sampling and tracing perturb execution.

The largest sampled location is _raw_spin_unlock_irqrestore (baseline 41.21%,
v2 39.70%), mainly under sock_def_readable -> __wake_up_sync_key on the loopback
TCP receive/wakeup path. IRQ-disabled sampling can be attributed to IRQ restore,
so this does not mean that unlocking itself costs forty percent, or prove spinlock
contention. Preserve the complete call paths rather than inventing a userspace
mutex rewrite. v2 userspace samples include H1 resume clusters 2.68%/2.41%,
response reset 1.09%, parser consume 1.03%, async_write 0.99%, async_next 0.84%.
Flat reports, call stacks, perf data and syscall counts are in profile/.

Use the existing CNETMOD_IOURING_SUBMIT_BATCH control for a diagnostic: unchanged
v2 binary, 16 versus 64, three balanced blocks, six-second measurements, software
syscall/wakeup counters. The paired median is RPS +1.75%, CPU/request -1.92%,
p99 -10.53%, RSS +5.84%. RPS remains inside the A/A spread; do not claim a proven
network gain. Per-response io_uring_enter drops 45.93% and sched_wakeup 5.48%
by paired medians, supporting a concrete reduction in submission work.
The first harness run had an unremoved recordpid wait and stopped after one
load; it is preserved under batch-screen/ and excluded. Corrected complete
results are isolated under batch-screen-v2/.

Production remains the v2 cancellation fix only; every HTTP cleanup experiment
has been reverted. No default batch size or SQPOLL option has changed. A fresh
matrix-batch64/ compares original/16 against v2/64 for all six profiles and all
4/8/16 tiers with balanced blocks/eight-second measurements. Stop immediately
if any completed profile loses over 1% RPS or adds over 1% server CPU/request.
It is a configuration experiment, not a reason to waive an adverse profile.
### M3 batch64 gate stopped; no performance candidate accepted

The uninstrumented configuration matrix stopped at its first complete profile:
four-worker persistent HTTP RPS -1.0639%, CPU/request +0.8240%, p99 -11.28%,
RSS -5.04%. Its RPS blocks are -1.06%/+2.27%/-5.71%. Keep the failed row and
all twelve processes; do not round -1.0639% into the -1% acceptance boundary.
No later worker tier is claimed. Batch64 remains diagnostic only; default 16
and SQPOLL-off are unchanged. All HTTP cleanup edits remain reverted.

### M3 live CPU reference and wakeup timeline

A diagnostic-only reference adds one low-duty thread on each of the four
server CPUs. Every 100 ms it executes the same 524,288-step scalar dependency
chain and records wall/thread CPU time and deadline-to-return delay. It is not
used for any throughput gate or rank estimate. Six unchanged-server controls
range 530.8K–568.1K RPS; the per-core medians for that fixed computation are
0.5722–0.5791 ms. Scalar execution speed alone does not explain this roughly
seven-percent throughput span. This does not rule out memory/network costs.
The reference thread's p99 wake delay ranges 0.198–3.685 ms across controls.

Two low-volume sched_waking/sched_switch captures matched 252 reference wakeups
each with no missing matches. Their waking-to-switch p99s are about 3.920 and
2.019 ms; deadline-to-waking p99s are 0.098 and 0.136 ms. Those early reports
called that field ready_to_switch, but sched_waking precedes actual runqueue
activation. Do not equate it with a measured enqueue-to-run interval.

A later capture adds sched_wakeup and confirms the distinction, again matching
252 of 252 active-window wakeups: deadline-to-waking p99 0.125 ms,
waking-to-ready 0.0115 ms, ready-to-switch 1.484 ms, switch-to-reference 0.0111 ms.
The total p99 is 1.549 ms; component percentiles must not be summed. This shows
where delay occurred in that diagnostic. It is not the HTTP/WS request p99 and
does not prove every earlier throughput change has the same cause.

The kernel is 6.18.54.1-microsoft-standard-WSL2, HZ=250, runtime preemption
reports '(none) voluntary full lazy', netdev_budget_usecs=8000 and budget=300.
These were read, not changed. A separate NET_RX entry/exit capture records 8.23M
events (about 600 MiB), so treat its rates/latencies as perturbed diagnostics.
It matches 248/248 wakeups and finds NET_RX overlap in some ready intervals;
one 1.226-ms ready wait overlaps 0.871 ms of NET_RX. Its different delay pattern
does not establish that the configured NAPI budget alone caused all old tails.
Do not silently replace the failed gate with this heavily instrumented run.
Raw perf data, streaming parser, reference samples and decompositions are in
wakeup/ and live-reference/. No clock/power/priority/host-affinity/kernel/network
policy was changed to obtain a faster number.

### M3 retained source validation

Current worktree implementation changes are only the v2 receiver cancellation
safety repair. It queues a caller-owned cancellation when SQ is full, waits
for its acknowledgement and the terminal receive CQE, and preserves lazy task
execution. No HTTP cleanup candidate, new public method, new allocator or
batch/SQPOLL default change remains. Performance acceptance has NOT cleared;
there is no accepted new throughput gain or updated first-place projection.

The final retained source was rebuilt and passed Release parser 35, response
30, router 31, H2 stream 13, HPACK 9, SSE 15 (133), plus stream-write checks
including eight full-SQ lazy-stop cycles. Fresh ASAN regression and real-server
HTTP/WS churn pass. ASAN also passes 256 fragmented parse-error/half-close/RST/
conflicting-framing connections, with a healthy response afterward.

The final 4/8/16-worker functional smoke passes H2/h2c/H3 (90,000 requests),
WS validation (21 cases), plaintext/TLS gRPC framing and status, and Gateway
H2/H3 (60,000 requests plus seven compressed-body comparisons at each tier).
These are correctness checks, not a substitute for the failed throughput gate.
Logs use final-* and smoke-retained/gateway-smoke-retained paths under the
independent artifact root. Temporary CMake test targets are restored to the
exact original adapter configuration. No commit or push was performed.
Final normal H1/H3 build succeeds after restoring the exact original adapter
CMake bytes. H1 SHA256 remains 9858690edc497f7b3fbae2a5901029d92d9e109e722bbe4b67fdecb779442493;
HEAD remains 1852b45d. AGENTS generation, JSON boundary and whitespace checks
pass. No benchmark/receiver/proxy process or owned uprobe remains running.

The batch64 boundary was independently checked from the K-format throughput
lines (avoiding the rounded printed duration): paired median -1.0651%, still
outside the -1% gate. This cross-check does not change the rejection.

Evidence is preserved in README.md, binary-manifest.json, driver-manifest.json,
environment.json and scripts/ under the artifact root. Eight distinct executable
snapshots cover ten paths; verified hard links release 32.3 MiB of duplicate
native /tmp storage. Six large traces were losslessly compressed, with a full
SHA256 decompression check before removing originals, releasing 968.1 MiB.
compressed-trace-manifest.json maps all recoverable raw files; no adverse
measurement or trace was discarded. The exact source/test patch is
retained-cancellation.patch. Driver sources and raw request fixtures are copied
into this artifact root so cleaning older experiment folders cannot lose them.

### 2026-11-17 — SQPOLL reconnect repair, correctness stage

- Worktree remains `new/httparena-gap-closure`, HEAD `1852b45d`; no commit/push.
- A fresh shared-poller candidate fixes pending accounting but still produces
  1,195,835 reconnects and four read errors in eight seconds (250,282 responses).
  Diagnostic CQEs include ENOBUFS, and direct instrumentation confirms failed
  SQ acquisition with `pending=0, published=256`. Full SQ allocation failure is
  returned by ordinary reads/writes, causing healthy connections to close.
- On SQPOLL only, prepare_sqe publishes pending entries and uses liburing's
  SQ-space wait before reacquiring. Raw get_sqe keeps its non-waiting contract.
  Pending count after submit uses userspace sqe_tail-sqe_head for SQPOLL;
  ordinary rings retain their existing partial-submit accounting.
- Shared single poller with pressure handling: 530,887 responses in eight
  seconds, no unexpected reconnect/read errors, 66.35K RPS. This is a diagnostic,
  not an accepted gain. Per-loop pollers in the same diagnostic reach 531.42K
  RPS with no unexpected reconnect/read errors. Remove the singleton broker.
- CNETMOD_IOURING_SQPOLL=1 is explicit opt-in; default is off. Requested SQPOLL
  initialization failures throw rather than silently running a different mode.
  SQPOLL excludes SINGLE_ISSUER/DEFER_TASKRUN/COOP_TASKRUN. No host configuration
  changes; no ring-fd registration change; submission batch remains 16.
- Release checks in BOTH modes: parser35/response30/router31/H2stream13/HPACK9/
  SSE15 pass, plus stream writes, cancellation, EOF and eight full-SQ lazy-stop
  cycles. A new SQPOLL assertion verifies prepare_sqe recovers capacity from a
  saturated raw SQ. Independent ASAN regression passes in both modes.
- ASAN real baseline, HTTP churn, WS churn pass at 4/8/16 workers. Baseline must
  have zero reconnects. Churn reconnect counts must stay within quota-derived
  bounds; all runs require zero connect/read/timeout and status errors.
- WSL fdinfo reports SQ thread IDs in a different numbering context. Actual
  SQPOLL tasks ARE visible in /proc/SERVER/task on this kernel; per-thread server
  CPU already includes them. Report poller subset separately, never add it twice.
- Frozen Release candidate SHA: c02f5a6541554f7867fd20997ba7ab3e58dffcb1579aaa8067dbf4de04ca0ebd.
  Performance matrix: original/default candidate/SQPOLL candidate, balanced six
  slots per block, three blocks, 4/8/16 workers, six-second samples after warmup,
  16 generator threads, 4096 connections, one generator, no overlapping builds.
  Raw scripts/binaries/logs: /home/cnetmod-sqpoll-repair-20261117. Acceptance pending.


### 2026-11-17 — Completed SQPOLL comparison, acceptance withheld

Final source places SQ pressure handling in a private cold/noinline function.
Transient EINTR/EAGAIN/EBUSY submission results retain published work through the
SQ-space wait. Frozen candidate SHA is
9bf78c14bd05a4670dcb1fd597e8835ce35e683346b6a9fbf838d66b21dc1f03.
Both-mode Release and ASAN regressions pass for this source. The actual 4/8/16
ASAN HTTP/WS runs pass. A short overlap with the final ASAN workload invalidated
one performance attempt, retained in cold/overlap-invalid and excluded in full.
The clean matrix uses an exclusive load lock. Desktop update interrupted one
block; the entire block was rerun, with old rows in cold/interrupted-block.

All 162 final matrix samples completed with status/error/quota checks passing.
Long-connection runs have zero unexpected reconnects; short connections retain
the explicit ten-request/frame reconnect quota. Cross-protocol SQPOLL smoke at
4/8/16 also passes H2/h2c/H3 (90,000 requests), 21 WS validation cases and plain/
TLS gRPC byte/status checks. These are correctness results.

The table below reports median changes over three balanced blocks. Default is
new default versus original; SQPOLL is enabled versus new default. CPU includes
all server task-group threads, including the poller subset. Positive CPU change
means more cost. Full raw rows, p99, memory, thread masks, ring identities and
scripts remain under /home/cnetmod-sqpoll-repair-20261117/cold.

```text
baseline 4 default RPS/CPU -0.22%/0.37% SQPOLL RPS/CPU 3.37%/-2.54% PASS
baseline 8 default RPS/CPU 1.33%/-0.72% SQPOLL RPS/CPU 6.41%/-5.88% PASS
baseline 16 default RPS/CPU 1.83%/-3.24% SQPOLL RPS/CPU -18.32%/26.25% PASS
limited 4 default RPS/CPU -0.48%/0.02% SQPOLL RPS/CPU -5.20%/11.11% PASS
limited 8 default RPS/CPU 6.16%/-5.72% SQPOLL RPS/CPU -21.48%/33.90% PASS
limited 16 default RPS/CPU -5.61%/5.49% SQPOLL RPS/CPU -31.22%/68.63% FAIL
ws-limited 4 default RPS/CPU -4.46%/3.71% SQPOLL RPS/CPU -1.35%/5.49% FAIL
ws-limited 8 default RPS/CPU -5.49%/6.07% SQPOLL RPS/CPU -11.93%/17.35% FAIL
ws-limited 16 default RPS/CPU 5.24%/-5.27% SQPOLL RPS/CPU -18.90%/39.94% PASS

```

Acceptance FAILED. Default 16-worker HTTP churn and 4/8-worker WS churn breach
the -1% RPS / +1% CPU-per-request gates. SQPOLL churn also regresses materially.
Local variation remains substantial, so neither gains nor equivalence are
established by passing numeric rows alone. No new performance improvement is
accepted, no leaderboard change projected, and no commit/push performed.
The opt-in code and safety repair remain local for further profiling.

### 2026-11-17 — Explicit I/O configuration and queue-pressure tuning in progress

Application now accepts application.sqpoll, application.sqpoll_idle_ms and
application.io_queue_depth. It passes io_context_options through the factory and
server_context. Explicit settings take precedence over diagnostic environment
variables. Existing callers without options retain environment-based behavior.
Validation bounds are queue depth 2..32768 and idle milliseconds 1..60000.
The existing execution-configuration comparison marks these changes as requiring
restart. Live ring replacement is not implemented or promised by this change.
Application and benchmark targets compile on Clang 23. A focused configuration
validation/reload regression is added and queued for execution after benchmarking.

The configured matrix uses queue depth 1024 and idle 1ms against original depth
256. This compares configurations as well as source revisions; it must not be
reported as a code-only improvement or as the new default. New default settings
remain depth 256, SQPOLL off and idle 20ms. The benchmark adapter temporarily
passes options through the real public constructor, with its source frozen under
/home/cnetmod-sqpoll-repair-20261117/configured/frozen. Restore temporary adapter
edits after validation. No commit or push. All runtime matrices/builds/profiling
share the exclusive load lock to prevent overlap.
### 2026-11-17 — First receive candidate, correctness checks

The configured 1024-entry / 1ms matrix completed all 162 samples. Its result is
not accepted as a universal tuning choice. HTTP churn still fails at four workers,
WS churn still fails at eight, and poller CPU remains higher. Preserve the full
configured/report.txt and matrix-report.json rather than selecting favorable rows.
A temporary test target initially omitted the ThinLTO/mold consumer flags; the
harness has been corrected using cnetmod_enable_release_codegen and explicit
mold linking. No product build failure is attributed to that harness error.

CPU-clock sampling at four CPUs captured both modes without lost samples. Many
SQPOLL samples land at IRQ restore on TCP wakeup paths, with task-work processing
also visible. This does not quantify idle spinning or lock contention by itself.
Keep the complete call graphs under configured/profile; avoid assigning all
_raw_spin_unlock_irqrestore samples to the cost of unlocking.

The next code candidate attempts one MSG_DONTWAIT receive on a fresh cleartext
HTTP connection before the existing async_read fallback. It uses socket::try_receive
in core; the Windows implementation declines the speculative receive and retains
normal IOCP startup. Cancellation is checked before and after the attempt, EOF
and errors preserve the existing connection handling, and fragmented H2 prefaces
still use the existing read loop. No steady-state speculative-read loop is added.

Clang 23 Release builds pass. New nonblocking/available-byte/EOF tests and the
133 protocol checks pass with SQPOLL off and on. The new I/O configuration
validation/reload case passes. ASAN rebuild is in progress; no performance claim
or commit/push. The complete candidate is archived under initial-read/frozen.

### 2026-11-17 — Reject speculative first receive; reuse owned-loop dispatch

The first-receive four-way matrix reached 144 valid samples after rerunning the
entire interrupted 16-worker HTTP block. Default HTTP churn changes at 4/8/16
were +1.29/+1.68/-0.55% RPS and -1.46/-2.12/+1.37% CPU/request. WS churn changed
+4.00/+2.90/-14.61% RPS, so the candidate is rejected. Old/new SQPOLL comparisons
are in initial-read/matrix-report.json; do not combine ratios from different runs.
The added try_receive API, HTTP startup attempt and associated test are removed.
The intent to check cancellation both before and after speculation was not fully
realized in that candidate: the archived source checks before the attempt. The
new candidate restores the original async_read cancellation path completely.

An entry/return uprobe attempt on drain_post_queue produced no samples because
its reactor call path was inlined. Empty traces are not evidence of zero posts.
The owned postbudget probe group has been removed. Instrumented same-binary
runs then varied initial-read and inline-admission flags independently. Logs
include CPU-thread time and wall time, sampled for large post batches. The old
queue processed batches up to 262; the speculative variant reached 285. Median
CPU per post rose from roughly 2.9us to 10-12us and sampled batch p95 reached
about 2ms. Admission dispatch eliminated batches >=32 in these diagnostics.
These instrumented figures are not throughput acceptance results. The temporary
logger/timing/diagnostic flags are archived and removed from production sources.

The next candidate changes only the shard admission call from spawn_guarded to
dispatch_guarded. It reuses the existing helper's owner-loop check and exception
handling, keeps the existing 64-accept bound, and needs no new scheduler queue or
service. Cross-loop dispatch behavior remains defined by that helper. It avoids
the per-connection detached-post allocation, post node and wake-pipe write when
already on the shard. The child owns the socket and connection-count guard.

Release builds pass, all 69 Application tests pass, and 133 protocol checks plus
stream-write/full-SQ regression pass with SQPOLL off and on. ASAN has rebuilt.
The candidate is archived under inline-admission/frozen and remains uncommitted.
SQPOLL YAML/options/reload validation changes remain local alongside it. No gain
from the rejected first-read variant is included in the tracker.


### 2026-11-17 — Keep startup settings in existing io_uring padding

The admission-only candidate passed 69 Application tests and both-mode Release
checks, then passed fresh ASAN regressions/stress. Its first completed four-worker
HTTP retention row failed (-1.56% RPS, +3.10% CPU/request; SQPOLL -4.71% RPS,
+4.64% CPU/request), so its transient validation service was stopped before
broader acceptance. Keep its partial matrix; do not claim 4/8/16 completion for
that candidate. The transient service uses the same 10240 descriptor and 64MiB
memlock limits as the CLI. Comparisons are paired within the same cgroup; do not
compare absolute rates across the earlier CLI and transient-service runs.

Assembly inspection found an independent layout change introduced by options:
original context allocation 0x178=376 bytes, configured context 0x180=384 bytes;
pending-SQE counter moved from +0x124 to +0x12c. Move the bool/unsigned startup
settings into existing padding after pipe_buf_ and before aligned wake_ov_. No
integer narrowing, forced packing or reduced input range. Fresh Clang 23 output
now allocates 0x178 and increments the counter at +0x124 again. This proves the
layout restoration, not a throughput gain. The candidate still uses the one-line
owned-loop admission change. New artifacts are under dispatch-layout.


### 2026-11-17 — Reject inline admission after complete matrix; test CQ capacity

The dispatch-layout matrix completed all 144 samples, with zero reported
connect/read/timeout errors and bounded quota-driven reconnects. Default
HTTP churn RPS/CPU changes at 4/8/16 were +0.02/-0.92%, +1.50/-0.37%,
-9.31/+2.05%. Default WS churn changed +2.54/-1.34%, +3.03/-2.50%,
-12.94/+0.20%. SQPOLL comparisons against the earlier same-mode binary were
HTTP -3.17/+2.32%, -0.94/+0.51%, -1.94/-0.41%; WS +1.03/-0.50%,
+0.26/-0.81%, +0.52/-3.89%. The candidate fails acceptance. The shard
admission spawn-to-dispatch change is removed completely; preserve the raw
adverse samples under dispatch-layout. No accepted throughput gain.

A separate perf-stat diagnostic counted actual io_uring_cqe_overflow events.
For 4/8/16 workers, off/on counts were 1145664/3429888,
610098/430572, 425123/233514. These system-wide counters cover complete
isolated trial lifetimes, including warmup, and instrumentation changes timing;
its RPS is not acceptance evidence. Read-only fdinfo also showed a 512-entry CQ
at capacity. This supports testing a larger CQ rather than increasing SQ batch
size or changing the worker schedule. The next candidate keeps the SQ depth at
256 and gives CQSIZE rings at least 4096 completion entries, including SQPOLL.
The SQ remains the admission limit; multishot completions need independent CQ
capacity. Unsupported CQSIZE fallback behavior remains intact.

The options member is moved after the pre-existing execution cpu_threads member
to preserve positional aggregate initialization of the two original fields.
YAML decoding assertions cover explicit off/idle/depth values when YAML support
is enabled. A YAML-disabled build does not validate those conditional assertions.
The completion-capacity candidate rebuilt successfully, passed 69 Application
and 133 protocol tests plus stream/full-SQ cases with SQPOLL off and on, and
passed fresh ASAN 4/8/16 long/short HTTP and short WS stress. Its formal matrix
is in progress. No commit/push or completed performance acceptance.


### 2026-11-17 — Correct CQ experiment attribution; guard external builds/tests

The completion-capacity matrix stopped in 16-worker WS block 2 because the
OLD baseline driver's thread 7 failed io_uring_queue_init with ENOMEM. No
response-based score exists for that sample. Physical available memory was
about 9.7GiB afterward; this does not establish the allocation failure's cause.
Do not label it a cnetmod socket/read failure or silently rerun only that slot.

Process ancestry then showed an unrelated includeToImport CTest -j4 started at
12:59:11, covering the entire CQ candidate matrix. Clang, migration and lint
children were also observed. Therefore ALL positive and negative CQ matrix
percentages in completion-capacity are exploratory overlap data, not acceptance
or proof that the CQ change caused its apparent regressions. Earlier verbal
attribution is withdrawn. Keep all data; do not keep the good profiles alone.
The independent overflow counters predate this CTest start, and still justify
investigation, but do not themselves prove a faster server.

The new workload_guard.py checks compiler/build/test processes before each
trial. guarded-measure.py also samples them during load and records matching
PIDs/commands/timestamps in external_workloads. It returns 74 on detected
overlap while preserving the driver status and samples. The guarded reporter
rejects overlap explicitly. completion-capacity-clean is a NEW full matrix,
not a rewrite of the contaminated directory; it waits for unrelated work and
holds the existing single-loader lock. No unrelated process is killed.

A separate YAML-enabled Clang 23 Release build passed all 72 Application tests
with SQPOLL env off and on. These cover the explicit YAML backend values as well
as the normal application validation/restart contract. The performance harness
is not run during this build/test phase. No performance acceptance, commit,
push, or rank gain has been recorded.


### 2026-11-17 — Complete guarded twenty-second comparison and reject CQ floor

The paused project processes were resumed automatically after the complete
72-sample A/A matrix. Its same-binary median RPS/CPU differences at 4/8/16
were HTTP -0.49/+0.68%, +0.95/-0.67%, +2.72/+3.10% and WS
-1.43/+1.66%, -6.46/+6.39%, +4.71/-3.91%. Six-second sampling is insufficient
for precise one-percent equivalence. No candidate acceptance follows from it.

The separate completion-capacity-long matrix extends each sample to twenty
seconds and completes 144 guarded samples at 4/8/16 workers. Each observed
external-workloads array is checked by the reporter. Default HTTP RPS/CPU
changes were +2.03/-2.15%, -3.75/+4.07%, -3.86/+3.91%. SQPOLL HTTP changes
against the prior SQPOLL binary were +5.58/-5.61%, -1.98/+1.97%,
+14.85/-10.46%. Default WS changes were +8.48/-8.09%, +0.16/-0.05%,
+1.54/-0.66%. SQPOLL WS changes were +0.59/-0.57%, -0.21/+0.21%,
+4.14/-3.92%. All completed samples satisfy the request-error/reconnect checks.
The complete revision fails the HTTP retention gates. Restore the original
CQ sizing in both modes. No new accepted gain or ranking projection.

Temporary native executables disappeared between sessions and a transient
service was stopped during WSL shutdown. The first incomplete startup is kept
under interrupted-start. Recover archived binaries with SHA verification and
hold a foreground WSL session for the full finite service lifetime. The completed
long matrix uses original 45333cab, earlier SQPOLL 9bf78c14 and candidate
49c09261. Its rejected candidate is now persistently archived in binaries.

The other project finished before the long rerun, so it required no second
pause. First-window process identities and successful restoration remain in
paused-test-processes-first-window.json. No benchmark remains after completion.
The retained changes still require independent performance acceptance. No
commit or push. Temporary adapter/CMake scaffolding is restored after final
functional verification.


### 2026-11-17 — Remove owner-loop self wakes without changing deferred posting

The retained binary 6719eaec was frozen separately from the rejected CQ floor.
A same-binary diagnostic screened CQE budgets 64/256/512/1024 at 8/16 workers
in both modes. It does not establish an accepted setting. The retained-version
formal matrix was stopped after the first complete four-worker HTTP profile
observed -1.56% RPS/+1.69% CPU in default mode and -0.54%/+0.55% in SQPOLL.
Its later WS samples are partial. Do not report new 8/16 results for that matrix.

Source inspection found every owner-loop post still writes the wake pipe.
The new private io_uring candidate suppresses wake writes only on the driving
loop, drains a snapshot of posted tasks before waiting and after completion
processing, and skips a blocking CQ wait when posts were processed. Foreign
producers continue to write the pipe. Deferred queue order and caller-owned
post-node lifetimes are retained. No public API or other backend is changed.

A new continuous owner-post/timer regression exposes an incomplete first
implementation. With DEFER_TASKRUN, a busy non-waiting run tick must still enter
GETEVENTS. Without it the five-millisecond timer stalls and timeout returns 124
at eight seconds, recorded in timer-proof-before.status. The final candidate
performs that nonblocking completion entry on busy owner-post ticks too.
Self-post chains, foreign wakeup, timer progress, full-SQ cancellation and
both-mode 133 protocol checks pass. Fresh ASAN long/short HTTP and short WS
stress at 4/8/16 passes. Candidate SHA is f2dc6acc4d3b236634263c7465ead989e7d360fc7b910525f4bfcf7f5dd60b19.

The extra UDP suite exposed a pre-existing GRO test assumption. Restoring the
old scheduler and repeating five runs still fails twice. Linux UDP_GRO may
return ordinary datagrams or groups. The corrected integration check validates
all 256 payload bytes, segment boundaries and required metadata for every
coalesced buffer across available receive batches. It still fails loss,
corruption, malformed boundaries and missing coalesced metadata. All 17 UDP
cases pass with the candidate. Reference is the Linux udp(7) UDP_GRO contract.

The guarded final matrix prioritizes workers 8,16,4 and uses twenty-second
balanced comparisons against published baseline and prior SQPOLL. Frozen code,
SHA and logs are under /home/cnetmod-sqpoll-repair-20261117/owner-post.
A missing /tmp reference executable caused an unscored preparation failure.
The runner now restores every native binary and control helper before loading
traffic and holds a foreground WSL session. Performance acceptance remains
pending. No commit or push.


### 2026-11-17 — Preserve reactor scheduling and coalesce owner wake notifications

The first owner-post candidate completed HTTP at 8/16 and WS at eight workers.
HTTP default RPS/CPU changes were +1.77/-1.13% and +1.80/-2.17%. SQPOLL HTTP
was +6.48/-5.93% and -3.04/+2.90%, so acceptance failed. Stop the incomplete
matrix without reporting unmeasured four-worker or complete 16-worker WS rows.

The next candidate drained CQ before posts and kept an owner-only pending bit
in existing padding. Its completed HTTP default 8/16 rows were +12.51/-10.11%
and +6.54/-5.48%. SQPOLL HTTP was +4.83/-3.10% and +1.36/-1.22%. WS default
8/16 was -5.85/+7.35% and +2.97/-2.44%. SQPOLL WS was +6.10/-5.50% and
+0.22/-0.04%. Reject the entire candidate for eight-worker WS. Four-worker
HTTP is only a partial first block. Keep all adverse data under owner-post-after-cq.

The current owner-wake-coalescing candidate restores the original CQ wait and
post-dispatch sequence entirely. Owner posts share one pipe notification until
the wake CQE is processed. Clear the pending bit before dispatching posts, so a
callback that posts another callback requests the next notification. Foreign
producers always write independently and never touch owner-only pending state.
Retry interrupted writes, and mark pending only after a successful write or
EAGAIN proving an existing pipe notification. This requires no extra GETEVENTS,
queue drains, queue type or public API. The owner bit retains the existing
376-byte context layout. Both-mode 133 protocol and stream/full-SQ/post-chain/
foreign-wake/timer checks pass, UDP 17 passes, and ASAN long/short HTTP and
short WS stress at 4/8/16 passes. Performance acceptance is pending.

Artifacts and immutable candidates remain in their separate directories. No
commit or push. Temporary CMake check targets remain until final validation
and must be restored from owner-post-cmake-before.txt afterward.


### Restrict owner-post bypass to SQPOLL

The notification-coalescing candidate is rejected. The completed eight-worker
WS churn row has median default RPS -2.13%, CPU/request -1.75%, and SQPOLL RPS
-2.99%, CPU/request +3.28%. Its three balanced blocks and the later partial HTTP
row are preserved in owner-wake-coalescing. No complete 4/8/16 result is claimed
for that candidate. The runner was stopped after allowing its active sample to
finish. No compiler overlapped the measured samples.

The next candidate restores ordinary ring wake and dispatch behavior. Only
SQPOLL owner posts bypass the pipe and drain after CQ work. Foreign posts keep
the pipe notification. SQPOLL independently publishes completions, so this path
does not depend on a DEFER_TASKRUN owner enter. The pending flag prevents a CQ
wait while local posts need dispatch. It is cleared before draining posts so
recursive posts retain their next-tick wake. No extra GETEVENTS, CQ enlargement,
public scheduler API or default SQPOLL enablement is introduced.

Both-mode Release and ASAN checks are rebuilt before fresh comparisons. Data
belongs in sqpoll-owner-dispatch. Performance acceptance remains withheld.

The owner-dispatch matrix completed 144 guarded samples. The table shows
medians of the three paired block differences, in percent. SQPOLL CPU
includes the poller threads once.

| Profile | Workers | Default RPS | Default CPU/req | Default P99 | SQPOLL RPS | SQPOLL CPU/req | SQPOLL P99 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| HTTP churn | 4 | +1.22 | -0.85 | -25.89 | +0.73 | -0.71 | +4.20 |
| HTTP churn | 8 | -2.20 | +1.65 | +4.08 | -1.52 | +1.37 | -11.16 |
| HTTP churn | 16 | +1.04 | -0.24 | -7.29 | +5.64 | -4.08 | +2.00 |
| WS churn | 4 | +0.81 | -1.09 | +3.84 | -0.84 | +0.90 | +1.55 |
| WS churn | 8 | +3.16 | -3.67 | +1.57 | +3.88 | -3.68 | +0.67 |
| WS churn | 16 | +5.78 | -4.75 | -11.92 | -4.59 | +4.78 | +12.77 |

Eight-worker HTTP and sixteen-worker SQPOLL WS block acceptance. The host
sample also found Magpie and Quark Cloud Drive using CPU during the matrix.
Both processes were left running. All adverse samples are retained.

#### SQPOLL submit batch and HTTP receive buffers

A same-binary comparison isolated the SQPOLL submit batch on 16-worker WS
churn. Each batch used six eight-second samples in three balanced blocks.
The baseline batch was 16. Queue depth, idle timeout and CPU placement stayed
fixed. The 24 validated samples are in `sqpoll-batch-comparison/ws-limited`.

| Submit batch | RPS | Total CPU/req | Poller CPU/req |
| --- | ---: | ---: | ---: |
| 4 | -8.34% | +8.80% | +7.70% |
| 8 | -1.07% | +0.25% | +0.04% |
| 32 | -6.71% | +6.99% | +6.33% |

The default batch stays at 16. The next binary uses uninitialized storage
for both cleartext HTTP receive buffers. The initial protocol check and
parser use only the length returned by read. This removes two potential
8192-byte clears without changing read sizes, receive ownership or parsing.
The HTTP and HTTP/3 build and the both-mode stream and protocol checks passed.
The paired 4/8/16 screening matrix uses eight-second samples and keeps the
twenty-second acceptance matrix separate.

The eight-second screen completed all 144 samples. Relative to the respective
default and SQPOLL baselines, the block medians were:

| Profile | Workers | Default RPS | Default CPU/req | SQPOLL RPS | SQPOLL CPU/req |
| --- | ---: | ---: | ---: | ---: | ---: |
| HTTP churn | 4 | -4.83% | +5.67% | -1.29% | +1.15% |
| HTTP churn | 8 | -0.26% | +0.70% | +10.48% | -9.88% |
| HTTP churn | 16 | +2.40% | -1.93% | +8.76% | -8.10% |
| WS churn | 4 | -0.81% | +0.88% | +4.83% | -5.11% |
| WS churn | 8 | -1.61% | +1.51% | +2.90% | -2.33% |
| WS churn | 16 | +9.51% | -7.08% | +0.68% | -0.51% |

The buffer change is reverted. Sixteen-worker SQPOLL WS P99 worsened by
18.51%. In the new binary, pollers accounted for 70–76% of total SQPOLL CPU
across the eight- and sixteen-worker rows. Even where the new binary improved
over the old SQPOLL binary, enabling SQPOLL cost 22–53% more CPU per request
than leaving it off at those worker counts.

The Application config now resolves `io_profile: short_connections` to the
ordinary backend and `io_profile: long_connections` to SQPOLL. The existing
queue depth, idle timeout, legacy boolean and restart classification are
preserved. The profile and boolean cannot be set together. Fixed files and
fixed buffers are outside the current socket path.

#### I/O profile comparison on the same binary

The 4/8/16-worker comparison used one Release binary, the same CPU ranges,
4096 connections, queue depth 256, SQPOLL idle 20 ms, and submission batch 16.
The HttpArena adapter selects the same backend mode through its startup
environment switch. Each row compares two six-second samples per mode in
balanced order, with the server restarted between samples. CPU includes
the kernel poller threads. All 48 closed-loop samples passed request-error
and reconnect validation.

The table shows SQPOLL relative to ordinary io_uring. Positive P99 and
CPU/request changes indicate higher cost.

| Scene | Workers | RPS | CPU/req | P99 |
| --- | ---: | ---: | ---: | ---: |
| HTTP churn | 4 | -0.63% | +5.63% | -4.46% |
| HTTP churn | 8 | -15.01% | +22.54% | +18.05% |
| HTTP churn | 16 | -30.12% | +57.38% | +31.37% |
| HTTP keep-alive | 4 | -10.64% | +13.39% | +4.66% |
| HTTP keep-alive | 8 | +6.37% | -4.87% | +94.73% |
| HTTP keep-alive | 16 | -16.04% | +21.25% | +113.32% |
| WS churn | 4 | +5.64% | -2.53% | -4.94% |
| WS churn | 8 | -14.55% | +21.13% | +25.71% |
| WS churn | 16 | -29.20% | +52.18% | +57.95% |
| WS keep-alive | 4 | +6.92% | -6.40% | 0.00% |
| WS keep-alive | 8 | +6.24% | -6.07% | +83.53% |
| WS keep-alive | 16 | -25.61% | +39.53% | +6.55% |

These are paired local comparisons in WSL. The saturated tail values
describe latency at each mode's own achieved rate. Fixed-rate testing uses
the same endpoint at 10,000 offered requests/s to measure latency at an
equal target rate. Raw samples are archived in `io-profile-comparison`.

The fixed-rate test used zrk 2.3.0, 1024 connections and two 20-second
samples per mode in balanced order. All twelve samples achieved at least
99% of target without request errors. An initial ten-second pair missed
that threshold and is archived separately.

| Workers | Ordinary P99, µs | SQPOLL P99, µs | Ordinary CPU/req, µs | SQPOLL CPU/req, µs |
| ---: | ---: | ---: | ---: | ---: |
| 4 | 237.5 | 1354.5 | 20.26 | 401.84 |
| 8 | 229.5 | 279.0 | 20.91 | 803.38 |
| 16 | 251.5 | 323.5 | 21.84 | 1606.14 |

Four additional eight-worker samples varied only the SQPOLL idle timeout.
The startup-only probe supplied the same ring parameter as the Application
setting and logged the effective value. The 20 ms control averaged 803.82 µs
CPU/request and 291.5 µs P99. At 1 ms, CPU/request fell 1.29% to 793.45 µs
while P99 rose 4.97% to 306.0 µs. The idle change was not adopted.

#### Isolate HTTP/2 session allocation from the common connection frame

The candidate keeps the existing cleartext and TLS HTTP/2 entry points out
of line under Clang and GCC. Accept scheduling, protocol recognition, socket
ownership and cancellation stay on their existing paths. ThinLTO disassembly
shows the common frame request at the shard admission site decrease from
17,536 to 13,824 bytes. The HTTP/2 entries allocate on their own paths,
and the common frame still embeds HTTP/1 child coroutine storage.

Both variants were built sequentially in one Release cache. Artifacts and
local results live in `http2-frame-isolation`. The candidate completed
60,000 HTTP/2 requests across h2c and TLS, 21 WebSocket cases, and six gRPC
checks across 4/8/16 workers. The frame reduction alone gives no performance
acceptance. Throughput and CPU/request must pass the related profile screen.

The 72-sample screen completed without request errors. An additional test
received HTTP/2 SETTINGS after splitting the client preface at each of its
23 internal byte boundaries. The candidate failed the throughput and CPU
limits in six of the eighteen rows and was reverted.

| Profile | 4 workers RPS / CPU per request | 8 workers RPS / CPU per request | 16 workers RPS / CPU per request |
| --- | ---: | ---: | ---: |
| HTTP churn | +4.53% / −3.93% | −6.12% / +7.02% | +21.04% / −17.25% |
| WS churn | −4.33% / +4.56% | −0.56% / +0.15% | +8.97% / −7.02% |
| HTTP keep-alive | −0.55% / +0.95% | +2.91% / −2.92% | −3.30% / +3.79% |
| HTTP pipeline | +10.23% / −9.49% | −0.77% / +0.89% | +9.26% / −8.81% |
| WS keep-alive | −2.20% / +4.05% | −5.90% / +6.29% | +18.82% / −16.68% |
| h2c | +3.37% / −3.54% | −2.25% / +2.37% | +0.46% / +0.79% |

Each row compares two six-second runs per binary in balanced order. The
raw samples include sizable baseline variation. The positive rows are
screening observations and give no retained gain or leaderboard projection.

One balanced 20-second block per targeted row gave 8-worker HTTP churn
+2.65% RPS and −3.95% CPU/request, and 16-worker HTTP keep-alive −0.05% RPS
and +0.20% CPU/request. The 8-worker baseline alone ranged from 732K to
968K RPS. The differences from the short screen leave those effects
unresolved. The other failing profiles have no 20-second confirmation.
The production source stays at the frozen baseline.

#### Develop comparison after the selective merge

The comparison rebuilt `56d3cde7` and `f2e5c6a8` in the same WSL Arch
Clang 23 Release build directory, with ThinLTO, mold and mimalloc. The local
adapter uses the same code for both revisions, with the unsupported optional
compression cache block removed. Both binaries ran ordinary io_uring in an
isolated loopback namespace. One generator ran at a time. Each row uses
two samples per revision in balanced order, with one second of warm-up.
The report divides server CPU time by successful responses.

For the 16 KiB buffered chunked fixture, the exact old binary sends both
`Content-Length: 0` and `Transfer-Encoding: chunked`. Readiness validation
rejects it even when curl decodes the full body. The isolated control uses
the merged code with valid framing and restores only the three writes per
chunk. It measures the batching effect and is not the exact old revision.

Binaries, hashes, runners and raw logs are archived in
`/home/cnetmod-develop-performance-comparison`. No commit or push was made
for the comparison.

The table shows throughput and CPU/request changes in that order. Static H2
uses the 20-second retest at all worker counts. The 8-worker HTTP and WS
short-connection rows and the 16-worker H3 baseline row also use 20-second
retests. Other rows use six-second samples. The chunked row uses the valid
three-write control. One short static-H2 sample lacked final validation
because the runner was edited during that sample. It is excluded.

| Profile | 4 workers | 8 workers | 16 workers |
| --- | ---: | ---: | ---: |
| chunked | 51.74% / -34.24% | 28.32% / -22.19% | 31.08% / -30.43% |
| static-h2 | -4.64% / 4.66% | -6.31% / 6.71% | 1.63% / 7.38% |
| h3 | 8.95% / -8.69% | -0.86% / 0.69% | -9.22% / 10.39% |
| limited | -6.51% / 8.11% | -5.21% / 5.63% | 4.64% / -4.73% |
| baseline | 4.79% / -4.11% | 24.56% / -20.71% | 5.87% / -6.98% |
| ws-limited | -0.66% / 2.65% | -2.16% / 0.88% | -2.74% / 2.89% |
| ws | -13.24% / 14.57% | 13.99% / -7.83% | -9.93% / 7.98% |
| pipeline | 12.36% / -10.54% | 3.97% / -3.38% | 9.03% / -8.97% |
| h2 | -6.54% / 7.24% | -6.99% / 7.85% | 3.25% / -2.64% |
| h2c | 0.96% / -0.61% | -3.09% / 3.39% | 3.76% / -3.18% |
| json-h2c | -5.62% / 5.41% | -3.4% / 3.02% | 10.75% / -10.29% |
| static-h3 | 0.3% / -0.31% | -1.72% / 2.31% | 1.9% / 1.37% |

Buffered chunk batching improved throughput and reduced CPU/request at all
worker counts. Static H2 CPU/request increased at all three counts. The
16-worker H3 baseline and the two 8-worker short-connection rows stayed
below the throughput gate in the longer repeat. Other short-sample
differences remain screening observations. The exact revisions were not
modified. The temporary chunk control source was restored and develop still
points to f2e5c6a8.

#### Retest with only the HTTP/1.1 chunked response change

The isolated candidate restores the HTTP/2 4 KiB borrowing threshold and
its test, and restores both HTTP/3 session files from `56d3cde7`. Its only
source and test differences from that revision are buffered HTTP/1.1
chunked response correctness and write batching, with their SSE test file.
The Release HTTP/3 executable is byte-identical to `56d3cde7`.

The WSL Clang 23 Release build passed the 131 required develop CTests,
without skips. Ordinary io_uring, CPU placement, network namespace and
loaders match the previous comparison. Two 20-second samples per variant
measure HTTP and WebSocket connection churn at 4/8/16 workers. Related
profiles use six-second samples. Raw logs and binaries are archived under
`/home/cnetmod-chunked-only-regression`.

All 84 measured samples passed request validation. The rows show throughput
and CPU/request changes relative to 56d3cde7.

| Profile | 4 workers | 8 workers | 16 workers |
| --- | ---: | ---: | ---: |
| limited | -4.62% / 6.02% | -6.93% / 7.95% | 14.07% / -10.23% |
| ws-limited | -0.06% / -0.09% | 16.74% / -14.39% | 7.02% / -4.65% |
| baseline | -1.13% / 1.16% | 9.38% / -7.6% | -1.71% / 1.8% |
| ws | 48.85% / -42.95% | -9.28% / 15.08% | -2.99% / 2.43% |
| pipeline | 2.71% / -2.72% | 2.82% / -2.85% | -2.02% / 2.09% |
| static-h2 | -2.49% / 2.67% | -8.17% / 9.38% | -11.74% / 10.62% |
| h3 | -1.77% / 1.8% | 3.76% / -2.17% | -2.69% / 0.39% |

The HTTP churn rows at 4 and 8 workers fail the -1% throughput and +1%
CPU/request limits. All WS churn rows cleared those numerical limits in
this block. The H3 binaries match byte for byte, so the H3 differences
measure variation in the environment. These data leave the cause of the
HTTP differences unresolved.

The four reverts are applied as unstaged edits in the local develop
worktree. The existing TLS test edit is preserved. No new commit or push.

#### Calibrate HTTP churn and verify the buffered chunk branch

Three balanced A/A blocks used the same `56d3cde7` executable through
two symlinks, for 24 validated 20-second samples. RPS and CPU/request
differences below are B relative to A.

| Workers | Block 1 RPS / CPU | Block 2 RPS / CPU | Block 3 RPS / CPU |
| ---: | ---: | ---: | ---: |
| 4 | +2.14% / −1.30% | −1.08% / +1.88% | −2.50% / +2.97% |
| 8 | −7.44% / +7.65% | +4.83% / −4.32% | +9.77% / −8.30% |

All three mixed request templates call the same integer response handler.
The POST template with chunked input still receives a small Content-Length
response. The cleartext chunked-send coroutine resumed zero times while the
baseline and candidate returned 1,311,671 and 1,465,623 responses respectively
in separate instrumented runs. A valid 16 KiB chunked response hit the
positive-control resume probe five times. The probes were removed.

ThinLTO disassembly preserves the sizes and instruction shape of admission
and ordinary HTTP/1.1 response handling. Relocations and jump-table placement
differ. The changed allocation inside the chunked branch is 672 to 640 bytes.
The dynamic probe shows that branch was inactive for these request templates.
There is no evidence of a new ordinary-response operation. The A/A limits
and these checks do not exclude code-layout effects. All diagnostic artifacts
are under `/home/cnetmod-chunked-path-diagnosis`.

The original chunked-only executable was rerun against the exact baseline
after A/A and probe validation. No probe was active during timing.
All 40 A/B samples passed request validation. RPS and CPU/request changes
below are relative to `56d3cde7`. Four- and eight-worker HTTP churn use
the median of three balanced blocks. The remaining rows use one block.

| Profile | 4 workers | 8 workers | 16 workers |
| --- | ---: | ---: | ---: |
| HTTP churn | −1.15% / +1.96% | −1.29% / +1.39% | −3.37% / +3.82% |
| WebSocket churn | −1.16% / +0.86% | −0.22% / +0.04% | +16.29% / −15.06% |

The HTTP block differences were −1.15%, −2.76%, +2.45% at four workers
and −3.04%, −1.29%, +2.65% at eight. The results change sign and remain
close to or within the A/A variation. The previously observed 16-worker
HTTP gain reversed in this repeat. The code-level cause is unresolved and
the one-percent gate is not cleared. No speculative source change was
made. The existing develop worktree edits remain local and uncommitted.

## 2026-11-27 - Detached task posting allocation screen

The current Engine board is recalculated in the target tracker using the
published board data and code. cnetmod leads Overall by 1,477.6 points and
trails the HTTP/1.1 leader by 497.6 points. This experiment targets the
connection admission path shared by HTTP churn and WebSocket churn.

The embedded-node candidate removes the two separate allocations used by
`detached_post_awaitable`. It preserves deferred execution, captures node
ownership before resuming, and destroys an unstarted frame through the existing
queue cleanup callback. A fresh Clang Release `test_task` passed, including
destruction of an unstarted coroutine when its context is destroyed.

The local screen used the chunked-only binary as the control, Clang Release
with ThinLTO and mimalloc, isolated loopback, then one ABBA block per profile
and worker count. Each measured sample lasted 6 seconds. All 36 samples
passed request validation, and no monitored workload overlapped.
These paired percentages are a screen, not a three-block acceptance test.

| Profile | 4 workers RPS / CPU per request | 8 workers | 16 workers |
| --- | ---: | ---: | ---: |
| HTTP churn | −6.31% / +7.60% | +0.56% / −0.82% | +0.24% / +1.00% |
| WebSocket churn | −3.13% / +3.84% | −3.02% / +2.72% | +1.03% / −0.51% |
| HTTP baseline | −2.79% / +2.89% | −0.30% / +0.24% | +5.39% / −5.21% |

The embedded-node candidate was removed from the source after the screen.
No retained performance gain is claimed. Source, binary digests and all
samples are archived under `/home/cnetmod-spawn-queue-validation`.

The smaller variant keeps the heap-allocated queue node and stores the frame
address directly in the callback argument. It removes one allocation without
embedding a node in the detached frame. The same Release task test passed.
The next 36 accepted samples used the same control and ABBA procedure.

| Profile | 4 workers RPS / CPU per request | 8 workers | 16 workers |
| --- | ---: | ---: | ---: |
| HTTP churn | +0.17% / +1.50% | +2.91% / −2.95% | +0.15% / −1.32% |
| WebSocket churn | +1.34% / −1.08% | −2.31% / +2.32% | −7.59% / +7.18% |
| HTTP baseline | −8.27% / +8.24% | +7.50% / −7.24% | +4.00% / −3.75% |

The 16-worker WebSocket measurements were below both control samples.
The one-block screens are insufficient to assign an exact regression to the
code. Neither variant warranted the full retention matrix. The original
spawn source was restored and both variants remain in the run archives only.
The smaller variant is archived under `/home/cnetmod-spawn-compact-validation`.

### Delayed requests at the published connection count

The prior timer design comparisons used 1,024 connections and approached
the 10 ms wait-imposed limit. This diagnostic reached the current profile's
32,000 held connections on the unchanged chunked-only control. It used
the official `/delay/10` raw request and the same route with `/delay/0`;
both submit io_uring timeouts. One 10-second sample per cell used the same
16 driver threads. All six samples completed with zero request errors and
zero reconnects.

| Workers | 10 ms throughput | 10 ms p99 | 0 ms throughput | 0 ms p99 |
| ---: | ---: | ---: | ---: | ---: |
| 4 | 260,670 req/s | 155.5 ms | 253,420 req/s | 147.0 ms |
| 8 | 385,230 req/s | 124.3 ms | 401,350 req/s | 162.0 ms |
| 16 | 658,250 req/s | 66.6 ms | 561,520 req/s | 91.0 ms |

These samples show the local closed-loop request cycle is well above 10 ms at
this load. Reducing the configured delay does not consistently increase
throughput. The single pairs cannot isolate client scheduling, kernel wakeups,
timer submit/completion cost or server queueing. Preserve the requested wait.
The diagnostics are under
`/home/cnetmod-spawn-compact-validation/async-diagnosis` and are not score inputs.


## 2026-11-27 - simdjson response writer

Migrate the HttpArena /json response DTO to the simdjson 5.0.0 Builder and
its native serialization hooks. Keep per-request DTO construction, all
response fields, UTF-8 validation and the same HTTP response API. The
adapter builds a static simdjson library pinned to f5d9dd09. The framework
and other adapter JSON paths still use their existing JSON implementation.

Arch WSL, Clang 23 Release, ThinLTO/mimalloc. Benchmark A and B used the
same cnetmod f2e5c6a8 worktree with the prior local HTTP/2 and HTTP/3
reverts. The only benchmark source change was the response writer.
The measurement used the upstream workload shapes, a separate loopback
namespace and one generator. All 48 measured samples passed request
validation. The first h2c warm-up launch failed before any measurement
because the URI fixture had CRLF endings. The runner normalized a copy.

| Profile | 4 workers RPS / CPU per request | 8 workers | 16 workers |
| --- | ---: | ---: | ---: |
| JSON TLS, 12 s reverse order | +9.00% / −8.20% | +1.28% / −1.38% | +10.01% / −9.52% |
| JSON h2c, 6 s | +17.32% / −14.59% | +14.44% / −12.83% | +15.31% / −14.01% |
| JSON gzip, 6 s | +5.73% / −4.96% | +2.92% / −2.71% | +3.40% / −3.24% |

The first six-second TLS block measured +24.33% / −0.68% / +7.54%
throughput at 4/8/16, including a large four-worker control difference.
The longer reverse block is reported separately. Each row reports one block,
so the numbers are screening evidence, not the full cross-profile gate or
an official score. Seven count/multiplier pairs matched across TLS, h2c,
and gzip, totaling 42 checked payloads. Invalid counts returned 400.

Raw samples, source, and binary hashes are under
`/home/cnetmod-simdjson-response-validation`. The integration is local to
the HttpArena adapter. No commits or pushes.

## 2026-12-01 - simdjson response writer acceptance

The current cnetmod worktree and the adapter were built twice in separate
directories. The baseline and candidate differ only in the HttpArena JSON
response writer. The candidate pins simdjson v5.0.0 at
`f5d9dd095573269f4984f934374ed638efd12acd`. Baseline SHA256 is
`324bc5ddbe6d482838fa429271d001ab719e086d98fbf1a95f5e385060afec30`;
candidate SHA256 is
`504958904f5fc8b97c3c194e4ddd17536bc652ba6780bd328ee4c91ed027fa4a`.
The candidate executable is 384,472 bytes larger.

Smoke requests covered seven count/multiplier pairs over TLS, h2c and gzip.
All 21 decoded payloads matched the baseline, and invalid counts 0, 51 and
`invalid` returned the expected 400 body. The final candidate also served
10,000 HTTP/2 and 10,000 HTTP/3 requests through nginx at each of 4, 8 and 16
workers. The Gateway checked seven direct and proxied compressed bodies.

### Same-binary A/A

The final CMake binary was linked to both variant labels. Six-second H2C and
compressed-JSON samples and twelve-second TLS samples produced:

| Profile | 4 workers | 8 workers | 16 workers |
| --- | ---: | ---: | ---: |
| RPS, JSON-TLS | +8.68% | +6.71% | +4.33% |
| CPU/request, JSON-TLS | -11.37% | -6.19% | -4.66% |
| RPS, JSON-H2C | -2.63% | -1.11% | -6.82% |
| CPU/request, JSON-H2C | +2.56% | +1.27% | +7.71% |
| RPS, compressed JSON | +2.68% | +0.60% | -4.80% |
| CPU/request, compressed JSON | -2.88% | -0.85% | +5.11% |

These are same-binary block differences, not candidate gains. They establish
the minimum noise that a measured result must exceed.

### Final A/B medians

Each row uses the median of three balanced blocks.

| Profile | Workers | RPS | CPU/request |
| --- | ---: | ---: | ---: |
| JSON-H2C, 1024 connections | 4 | +13.33% | -11.79% |
| JSON-H2C, 1024 connections | 8 | +13.32% | -11.78% |
| JSON-H2C, 1024 connections | 16 | +8.53% | -7.97% |
| Compressed JSON, 4096 connections | 4 | +7.66% | -8.05% |
| Compressed JSON, 4096 connections | 8 | +4.47% | -4.80% |
| Compressed JSON, 4096 connections | 16 | -0.67% | +0.81% |
| JSON-TLS, 4096 connections | 4 | +12.14% | -10.52% |
| JSON-TLS, 4096 connections | 8 | +2.69% | -2.71% |
| JSON-TLS, 4096 connections | 16 | +2.12% | -6.24% |

All medians remain inside the 1% regression gate. JSON-H2C is the only profile
that clearly exceeds same-binary A/A noise at every worker count. TLS and
compressed JSON are retained as no-regression evidence, not counted as accepted
throughput gains.

The 4096-connection H2C gate measured +15.42%, +17.93% and an initial -21.19%
at 4/8/16. The 16-worker result was rerun in three more balanced blocks:
+14.27%, +5.53% and +7.03%. Same-binary A/A blocks at the same load were
-2.25%, -8.96% and -4.47%. Preserve the adverse first block; the repeat
median is +7.03%, so there is no stable 16-worker regression, but the local
host does not establish a precise gain there. Compressed JSON at 16,384
connections measured +3.90%, +1.46% and +11.97% at 4/8/16.

### Rejected builder reuse

A thread-local simdjson builder removed per-response construction. Its
4096-connection, 16-worker H2C blocks were +1.42%, -48.20% and +6.00%. The
median +1.42% is below the A/A range, and the middle block is unusable.
Restore the per-request builder; do not retain thread-local scratch on this
evidence.

### Build and packaging state

The current-source CMake Release builds of both baseline and candidate pass.
The nginx Gateway image was rebuilt and the three worker counts completed
10,000 H2 plus 10,000 H3 requests. A full server Docker build was not accepted
as evidence: its Ubuntu package step inherited a dead
`127.0.0.1:7897` proxy and could not reach apt mirrors. The Dockerfile
contains the pinned simdjson source, but image publication still requires CI
network access.

Raw source, binaries, A/A blocks, A/B blocks, high-connection repeats,
gateway bodies and logs are under
`/home/cnetmod-simdjson-final-gate` and
`/home/cnetmod-simdjson-threadlocal-gate`.

Decision: retain the simdjson writer as the local HttpArena adapter candidate.
Do not commit or push it. Do not project a leaderboard rank until an official
CI image reproduces the H2C result and the TLS/compressed noise is resolved.

Independent review signed off on that exact local-candidate decision. It
confirmed the current worktree still uses the per-request builder and recommends
against submitting or publishing a score before the final Docker image is
built and measured.
