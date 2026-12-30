#!/usr/bin/env bash
set -euo pipefail
b=$(realpath "$1")
go build -o "$b/load" testing/bench/tcp_pair/load.go
trap 'if [[ -n "${pid:-}" ]]; then kill "$pid" 2>/dev/null || true; fi' EXIT
echo 'connections,round,server,roundtrips_per_second'
port=20675
for count in 1 64; do
  for round in 1 2 3 4; do
    order=(cn_echo asio_echo)
    if ((round%2==0)); then order=(asio_echo cn_echo); fi
    for server in "${order[@]}"; do
      port=$((port+1))
      taskset -c 2 "$b/$server" "$port" &
      pid=$!
      sleep .25
      kill -0 "$pid"
      rate=$(taskset -c 4-7 "$b/load" "$count" "$port")
      echo "$count,$round,$server,$rate"
      kill "$pid"
      wait "$pid" || true
      pid=
    done
  done
done
