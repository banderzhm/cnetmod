#!/usr/bin/env python3

from __future__ import annotations

import importlib.util
import pathlib
import socket
import subprocess
import sys
import tempfile
import time


def has_module(name: str) -> bool:
    return importlib.util.find_spec(name) is not None


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def wait_ready(proc: subprocess.Popen[str], timeout: float = 10.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        line = proc.stdout.readline() if proc.stdout is not None else ""
        if line.startswith("READY "):
            return
        if proc.poll() is not None:
            stderr = proc.stderr.read() if proc.stderr is not None else ""
            raise RuntimeError(f"interop server exited early: {proc.returncode}\n{stderr}")
    raise TimeoutError("interop server did not become ready")


def idle_deadline(port: int, message: bytes) -> None:
    # grpcio cancels on its own deadline. A raw HTTP/2 peer lets the server
    # prove that it terminates a suspended read without an incoming reset.
    from h2.connection import H2Connection
    from h2.events import DataReceived, StreamEnded, TrailersReceived

    with socket.create_connection(("127.0.0.1", port), timeout=3) as peer:
        h2 = H2Connection()
        h2.initiate_connection()
        h2.send_headers(1, [(":method", "POST"), (":scheme", "http"),
            (":authority", "localhost"), (":path", "/cnetmod.testing.grpc.EchoService/Chat"),
            ("te", "trailers"), ("content-type", "application/grpc"), ("grpc-timeout", "200m")])
        h2.send_data(1, len(message).to_bytes(5, "big") + message)
        peer.sendall(h2.data_to_send())
        start = time.monotonic()
        received = False
        status = None
        while True:
            packet = peer.recv(65535)
            assert packet, "closed without trailers"
            for event in h2.receive_data(packet):
                if isinstance(event, DataReceived):
                    received |= bool(event.data)
                if isinstance(event, TrailersReceived):
                    status = dict(event.headers).get(b"grpc-status")
                if isinstance(event, StreamEnded):
                    elapsed = time.monotonic() - start
                    assert received and status == b"4" and 0.15 <= elapsed < 2, (received, status, elapsed)
                    print(f"[ DEADLINE ] idle upload ended after {elapsed:.3f}s")
                    return
            peer.sendall(h2.data_to_send())


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: grpcio_cross_process_interop.py <grpc_interop_server.exe> <echo.proto>", file=sys.stderr)
        return 2

    required = ("grpc", "grpc_tools", "grpc_health", "grpc_reflection", "h2")
    if any(not has_module(name) for name in required):
        print("[  SKIPPED ] grpcio interop requires: pip install -r testing/grpc/requirements.txt")
        return 77

    import grpc
    import os
    import threading
    from grpc_tools import protoc
    from grpc_health.v1 import health_pb2
    from grpc_health.v1 import health_pb2_grpc
    from grpc_reflection.v1alpha import reflection_pb2
    from grpc_reflection.v1alpha import reflection_pb2_grpc

    server_exe = pathlib.Path(sys.argv[1])
    proto_file = pathlib.Path(sys.argv[2])
    port = free_port()

    with tempfile.TemporaryDirectory() as tmpdir:
        tmp = pathlib.Path(tmpdir)
        rc = protoc.main(
            [
                "grpc_tools.protoc",
                f"-I{proto_file.parent}",
                f"--python_out={tmp}",
                f"--grpc_python_out={tmp}",
                str(proto_file),
            ]
        )
        if rc != 0:
            raise RuntimeError(f"protoc failed: {rc}")

        sys.path.insert(0, str(tmp))
        import echo_pb2
        import echo_pb2_grpc

        backend = os.environ.get("CNETMOD_TEST_GRPC_BACKEND", "")
        command = [str(server_exe), str(port)]
        if backend:
            command.append(backend)
        proc = subprocess.Popen(
            command,
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        try:
            wait_ready(proc)
            channel = grpc.insecure_channel(f"127.0.0.1:{port}")
            grpc.channel_ready_future(channel).result(timeout=10)
            stub = echo_pb2_grpc.EchoServiceStub(channel)
            resp = stub.Say(echo_pb2.EchoRequest(name="python-grpcio", sequence=7, urgent=True), timeout=5)
            assert resp.message == "hello python-grpcio", resp
            assert resp.sequence == 7, resp
            compressed = stub.Say(
                echo_pb2.EchoRequest(name="gzip", sequence=9),
                timeout=5,
                compression=grpc.Compression.Gzip,
            )
            assert compressed.message == "hello gzip", compressed
            assert compressed.sequence == 9, compressed

            # Do not half-close until the first reply arrives. Buffering the
            # complete upload deadlocks here and must fail the test.
            release = threading.Event()

            def chat_requests():
                yield echo_pb2.EchoRequest(name="first", sequence=1)
                if not release.wait(10):
                    raise TimeoutError("no reply before half-close")
                for seq in range(2, 34):
                    yield echo_pb2.EchoRequest(name="x" * 8192, sequence=seq)

            chat = stub.Chat(chat_requests(), timeout=8)
            try:
                first = next(chat)
                assert first.sequence == 1 and first.message == "hello first"
                release.set()
                replies = list(chat)
                assert [r.sequence for r in replies] == list(range(2, 34))
                assert all(r.message == "hello " + "x" * 8192 for r in replies)
                assert chat.code() == grpc.StatusCode.OK
            finally:
                release.set()
                chat.cancel()

            # Cancel a suspended reader and reuse the channel immediately.
            done = threading.Event()

            def held_open():
                yield echo_pb2.EchoRequest(name="cancel", sequence=1)
                done.wait(8)

            cancelled = stub.Chat(held_open(), timeout=5)
            try:
                assert next(cancelled).message == "hello cancel"
                assert cancelled.cancel()
            finally:
                done.set()
            assert stub.Say(echo_pb2.EchoRequest(name="after"), timeout=5).message == "hello after"

            # A handler error after the headers must be reported in trailers.
            raw_chat = channel.stream_stream("/cnetmod.testing.grpc.EchoService/Chat")
            good = echo_pb2.EchoRequest(name="ok", sequence=1).SerializeToString()
            idle_deadline(port, good)
            prefix = "/cnetmod.testing.grpc.EchoService/"
            assert channel.stream_unary(prefix + "Collect")(iter([b"a", b"b"]), timeout=4) == b"ab"
            assert list(channel.unary_stream(prefix + "Watch")(good, timeout=4)) == [good] * 3
            print("[  STREAM  ] client and server streaming passed")
            broken = raw_chat(iter([good, b"\x0a\x08x"]), timeout=5)
            assert echo_pb2.EchoReply.FromString(next(broken)).message == "hello ok"
            try:
                next(broken)
                raise AssertionError("invalid protobuf unexpectedly succeeded")
            except grpc.RpcError as error:
                assert error.code() == grpc.StatusCode.INVALID_ARGUMENT, error
            print(f"[  DUPLEX  ] {backend or 'default'} first reply before EOF, "
                  "33 ordered replies, late error trailers passed")

            health = health_pb2_grpc.HealthStub(channel)
            health_reply = health.Check(
                health_pb2.HealthCheckRequest(
                    service="cnetmod.testing.grpc.EchoService"
                ),
                timeout=5,
            )
            assert health_reply.status == health_pb2.HealthCheckResponse.SERVING

            reflection = reflection_pb2_grpc.ServerReflectionStub(channel)
            reflection_reply = next(
                reflection.ServerReflectionInfo(
                    iter([reflection_pb2.ServerReflectionRequest(list_services="")]),
                    timeout=5,
                )
            )
            services = {item.name for item in reflection_reply.list_services_response.service}
            assert "cnetmod.testing.grpc.EchoService" in services, services
            assert "grpc.health.v1.Health" in services, services
            # A real grpcio client must receive a standards-compliant status
            # for an unregistered RPC rather than an HTTP-layer failure.
            unknown = channel.unary_unary(
                "/cnetmod.testing.grpc.EchoService/Unknown",
                request_serializer=lambda value: value,
                response_deserializer=lambda value: value,
            )
            try:
                unknown(b"", timeout=5)
                raise AssertionError("unregistered RPC unexpectedly succeeded")
            except grpc.RpcError as error:
                assert error.code() == grpc.StatusCode.UNIMPLEMENTED, error
            print("[  PYTHON  ] grpcio cross-process interop passed")
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=5)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
