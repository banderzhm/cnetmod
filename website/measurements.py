"""Individual HttpArena observations. Keep the run link with every row."""
import csv
import json

ROWS = [
    ("HTTP/1.1", "baseline", 4096, 4323166, "req/s", 8169158692),
    ("HTTP/1.1", "async", 32000, 2910396, "req/s", 8154277972),
    ("HTTP/1.1", "connections-1m", 1000000, 249956, "req/s", 8152526781),
    ("HTTP/2", "baseline-h2", 256, 16607629, "req/s", 8139002152),
    ("HTTP/2", "baseline-h2c", 256, 16977587, "req/s", 8139002152),
    ("HTTP/3", "baseline-h3", 64, 9317646, "req/s", 8143324206),
    ("HTTP/3", "static-h3", 64, 1059173, "req/s", 8143324206),
    ("WebSocket", "echo-ws", 4096, 4506062, "msg/s", 8148082215),
    ("WebSocket", "echo-ws-pipeline", 4096, 68523913, "msg/s", 8148082215),
    ("gRPC", "unary-grpc-tls", 256, 7343896, "req/s", 8004152051),
    ("Gateway", "gateway-h3", 64, 393832, "req/s", 8004152051),
    ("Database", "fortunes", 1024, 234290, "req/s", 8015630798),
]


def export(output, pr):
    columns = ("family", "workload", "connections", "throughput", "unit", "source")
    records = [dict(zip(columns, (*row[:-1], pr + str(row[-1])))) for row in ROWS]
    path = output / "benchmarks"
    path.mkdir(parents=True, exist_ok=True)
    with (path / "runs.csv").open("w", newline="", encoding="utf8") as stream:
        writer = csv.DictWriter(stream, fieldnames=columns)
        writer.writeheader()
        writer.writerows(records)
    (path / "runs.json").write_text(json.dumps(records, indent=2) + "\n", encoding="utf8")


def workload_table(pr, chinese):
    title, test, conn, rate = (("按负载核对原始记录", "测试与来源", "连接数", "吞吐量") if chinese else
                               ("Individual measurements", "Test and source", "Connections", "Throughput"))
    path = "../../benchmarks/" if chinese else "./"
    header = (f'<h2>{title}</h2><p><a href="{path}runs.csv" download>CSV</a> · '
              f'<a href="{path}runs.json" download>JSON</a></p>'
              f'<table class="runs"><thead><tr><th>{test}</th><th>{conn}</th><th>{rate}</th></tr></thead><tbody>')
    rows = "".join(f'<tr><th scope="row"><a href="{pr}{ref}">{case}</a></th>'
                   f'<td>{count:,}</td><td>{value:,} {unit}</td></tr>'
                   for _, case, count, value, unit, ref in ROWS)
    return header + rows + "</tbody></table>"
