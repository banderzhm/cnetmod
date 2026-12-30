# TCP echo on one worker

From a recursive clone, use Linux, CMake, Ninja, Clang with matching libc++ and
clang-scan-deps, Boost headers, liburing, Go and taskset. The test needs logical
CPU 2 and CPUs 4–7 available to the current process. Adjust the masks in run.sh
for a smaller machine. Run from the repository root.

```bash
b=$(mktemp -d)
cmake -S . -B "$b" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_COMPILER=clang++ -DCNETMOD_ENABLE_ALL_PROTOCOLS=OFF \
  -DCNETMOD_ENABLE_SSL=OFF -DCNETMOD_ENABLE_ORM=OFF \
  -DCNETMOD_USE_MIMALLOC=OFF -DCNETMOD_ENABLE_THIN_LTO=OFF \
  -DCMAKE_PROJECT_cnetmod_INCLUDE="$PWD/testing/bench/tcp_pair/pair.cmake"
ninja -C "$b" cn_echo asio_echo
bash testing/bench/tcp_pair/run.sh "$b" > "$b/results.csv"
cat "$b/results.csv"
```

The servers bind only to loopback. Each process uses a fresh port in the
20676–20691 range. The Go client uses a single outstanding 64-byte request
per connection and verifies each response. One second of warm-up precedes
three seconds of measurement. Alternate server order across four rounds.
The server uses a 4 KiB read buffer. Both implementations use their default
socket behavior and I/O backend. The test does not isolate kernel, client,
runtime or scheduler cost. It does not test HTTP, TLS or multicore scaling.

[Recorded output](results.csv) used cnetmod 822365ea, Boost 1.92, Clang 23.1.7,
libc++, Go 1.27, WSL2 Linux 6.18.58.1 on an Intel Core i9-14900K.
Each rate is an integer count per second. The website computes the median
of the four rates per server and connection count.
