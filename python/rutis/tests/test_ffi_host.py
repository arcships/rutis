"""Tests for the ctypes rutis-ffi binding (`rutis._ffi`) and embedded host API
(`rutis.host`). Runs on Python 3.9+ using only the standard library."""

from __future__ import annotations

import os
import sys
import threading
import time
import unittest
from pathlib import Path

from rutis._ffi import (
    ABI_VERSION,
    ERR_ABORTED,
    ERR_BUFFER_TOO_SMALL,
    ERR_CHANNEL_REJECTED,
    ERR_INVALID_HANDLE,
    ERR_INVALID_OP,
    ERR_INVALID_PARAMS,
    ERR_MODE_MISMATCH,
    ERR_RECV_TIMEOUT,
    ERR_REMOTE_THROWN,
    ERR_SERVICE_NOT_FOUND,
    GLOBAL_HANDLE,
    find_library,
    get_ffi,
    load_library,
)
from rutis.host import (
    AbortController,
    Host,
    NativeChannel,
    RutisFFIError,
    abi_version,
    manifest,
    pack_batch,
    ping,
    unpack_batch,
)


class DiscoveryAndMetadataTests(unittest.TestCase):
    def test_auto_discovery_abi_manifest_and_ping(self) -> None:
        lib_path = Path(find_library())
        self.assertTrue(lib_path.exists(), f"library not found at {lib_path}")
        self.assertEqual(abi_version(), ABI_VERSION)

        doc = manifest()
        self.assertEqual(doc["abi_version"], ABI_VERSION)
        self.assertEqual(len(doc["ops"]), 22)
        self.assertEqual(len(doc["digest"]), 64)

        pong = ping()
        self.assertEqual(pong["abiVersion"], ABI_VERSION)
        self.assertEqual(pong["manifestDigest"], doc["digest"])

    def test_env_override_discovery(self) -> None:
        resolved = find_library()
        prev = os.environ.get("RUTIS_FFI_LIB")
        try:
            os.environ["RUTIS_FFI_LIB"] = resolved
            self.assertEqual(find_library(), resolved)
            ffi = load_library()
            self.assertEqual(ffi.abi_version(), ABI_VERSION)

            os.environ["RUTIS_FFI_LIB"] = "/nonexistent/path/librutis_ffi.dylib"
            with self.assertRaises(OSError):
                load_library()
        finally:
            if prev is None:
                os.environ.pop("RUTIS_FFI_LIB", None)
            else:
                os.environ["RUTIS_FFI_LIB"] = prev


class BatchCodecTests(unittest.TestCase):
    def test_pack_and_unpack_roundtrip(self) -> None:
        frames = [b"", b"alpha", b"beta\x00gamma", bytes(range(256))]
        packed = pack_batch(frames)
        self.assertEqual(unpack_batch(packed), frames)
        self.assertEqual(unpack_batch(b""), [])
        self.assertEqual(pack_batch([]), b"")

    def test_unpack_rejects_truncated_buffers(self) -> None:
        with self.assertRaises(ValueError):
            unpack_batch(b"\x01\x02")
        with self.assertRaises(ValueError):
            unpack_batch(b"\x05\x00\x00\x00abc")


class NativeChannelTests(unittest.TestCase):
    def _pairs(self):
        cases = [("memory", lambda: NativeChannel.memory_pair())]
        if sys.platform != "win32":
            cases.append(("shm", lambda: NativeChannel.shm_pair(ring_capacity=65536)))
        return cases

    def test_send_recv_recv_into_batch_and_close_done(self) -> None:
        for label, factory in self._pairs():
            with self.subTest(transport=label):
                left, right = factory()
                with left, right:
                    self.assertEqual(right.try_recv_batch(), [])

                    with self.assertRaises(RutisFFIError) as ctx:
                        right.recv(timeout_ms=15)
                    self.assertEqual(ctx.exception.code, ERR_RECV_TIMEOUT)
                    self.assertTrue(ctx.exception.retryable)

                    payload = b"hello\x00native-channel"
                    left.send(payload)
                    self.assertEqual(right.recv(timeout_ms=500), payload)

                    left.send(b"")
                    self.assertEqual(right.recv(timeout_ms=500), b"")

                    # recv_into: explicit BUFFER_TOO_SMALL preserves frame, then auto_grow succeeds.
                    sample = b"zero-alloc-direct-buffer-frame"
                    left.send(sample)
                    small = bytearray(4)
                    with self.assertRaises(RutisFFIError) as too_small:
                        right.recv_into(small, timeout_ms=500)
                    self.assertEqual(too_small.exception.code, ERR_BUFFER_TOO_SMALL)
                    self.assertEqual(too_small.exception.details["needed"], len(sample))

                    n = right.recv_into(small, timeout_ms=500, auto_grow=True)
                    self.assertEqual(n, len(sample))
                    self.assertEqual(bytes(small[:n]), sample)

                    # Zero-alloc reuse of already large bytearray.
                    second = b"reuse-buf"
                    left.send(second)
                    n2 = right.recv_into(small, timeout_ms=500)
                    self.assertEqual(n2, len(second))
                    self.assertEqual(bytes(small[:n2]), second)

                    # Batch send + recv_batch + try_recv_batch.
                    batch = [b"f1", b"frame-two\x00x", b"f3"]
                    self.assertEqual(left.send_batch(batch), 3)
                    self.assertEqual(right.recv_batch(timeout_ms=500), batch)

                    left.send_batch([b"a", b"b"])
                    drained = []
                    deadline = time.monotonic() + 1.0
                    while len(drained) < 2 and time.monotonic() < deadline:
                        chunk = right.try_recv_batch()
                        if chunk:
                            drained.extend(chunk)
                        else:
                            time.sleep(0.005)
                    self.assertEqual(drained, [b"a", b"b"])

                    # Clean close yields None across all recv variants.
                    left.close("done")
                    self.assertIsNone(right.recv(timeout_ms=500))
                    self.assertIsNone(right.recv_into(small, timeout_ms=500))
                    self.assertIsNone(right.recv_batch(timeout_ms=500))
                    self.assertIsNone(right.try_recv_batch())

    def test_close_rejected_propagates_reason(self) -> None:
        for label, factory in self._pairs():
            with self.subTest(transport=label):
                left, right = factory()
                with left, right:
                    left.close("rejected", reason="bad-token")
                    with self.assertRaises(RutisFFIError) as ctx:
                        right.recv(timeout_ms=500)
                    self.assertEqual(ctx.exception.code, ERR_CHANNEL_REJECTED)
                    self.assertIn("bad-token", ctx.exception.message)

    @unittest.skipIf(sys.platform == "win32", "POSIX shm only")
    def test_shm_create_and_attach_roundtrip(self) -> None:
        host_ch, fds = NativeChannel.shm_create(ring_capacity=65536)
        peer_ch = NativeChannel.shm_attach(fds["shmFd"], fds["peerSendWakeFd"], fds["peerRecvWakeFd"])
        with host_ch, peer_ch:
            host_ch.send(b"from-host")
            self.assertEqual(peer_ch.recv(timeout_ms=500), b"from-host")
            peer_ch.send(b"from-peer")
            self.assertEqual(host_ch.recv(timeout_ms=500), b"from-peer")


class EmbeddedHostLifecycleTests(unittest.TestCase):
    def test_host_lifecycle_control_plane_and_watch_cancel(self) -> None:
        host = Host.start(
            config={"id": "py-host", "observability": {"mode": "metrics"}},
            local_runtime={"name": "py"},
        )
        try:
            self.assertEqual(host.id, "py-host")
            self.assertIsInstance(host.local_channel, NativeChannel)

            reconcile_report = host.reconcile(
                rows=[{"id": "r1", "name": "py:demo", "disabled": True}]
            )
            self.assertEqual(reconcile_report["failures"], [])

            edit_create = host.edit("create", id="r2", name="py:extra", disabled=True)
            self.assertEqual(edit_create["id"], "r2")

            host.edit({"action": "update", "id": "r2", "config": {"flag": True}})

            status = host.status()
            self.assertIsInstance(status["text"], str)
            self.assertTrue(any(r["name"] == "py" for r in status["runtimes"]))
            self.assertTrue(any(r["id"] == "r1" for r in status["rows"]))
            self.assertTrue(any(r["id"] == "r2" for r in status["rows"]))

            entries_all = host.entries()
            self.assertGreaterEqual(len(entries_all["entries"]), 2)
            entries_r2 = host.entries("r2")
            self.assertEqual(len(entries_r2["entries"]), 1)
            self.assertEqual(entries_r2["entries"][0]["status"], "disabled")

            diag = host.diagnostics(include_observability=True)
            self.assertFalse(diag["shuttingDown"])
            self.assertEqual(diag["observability"]["mode"], "metrics")

            check = host.check([{"id": "c1", "name": "py:demo", "disabled": True}])
            self.assertTrue(check["ok"])
            self.assertEqual(check["rows"][0]["id"], "c1")
            self.assertEqual(check["rows"][0]["status"], "disabled")

            with host.open_channel(transport="memory") as ch:
                self.assertIsInstance(ch, NativeChannel)
                ch.close("done")
            if sys.platform != "win32":
                with host.open_channel(transport="shm", shm_ring_capacity=65536) as shm_ch:
                    self.assertIsInstance(shm_ch, NativeChannel)
                    shm_ch.close("done")

            # Stream watch() iterator + AbortController cancellation.
            with AbortController() as abort:
                stream = host.watch(loader=True, services=True, abort=abort)
                def trigger_and_cancel() -> None:
                    time.sleep(0.03)
                    host.reconcile(
                        rows=[
                            {"id": "r1", "name": "py:demo", "disabled": True},
                            {"id": "r2", "name": "py:extra", "disabled": True},
                        ]
                    )
                    time.sleep(0.03)
                    abort.cancel()

                worker = threading.Thread(target=trigger_and_cancel, daemon=True)
                worker.start()
                events = list(stream)
                worker.join(timeout=5.0)
                self.assertFalse(worker.is_alive())
                self.assertGreaterEqual(len(events), 1)
                self.assertEqual(events[0]["kind"], "loader_changed")
                self.assertEqual(stream.outcome, "cancelled")

            host.edit("remove", id="r2")
            shutdown = host.shutdown(deadline_ms=3000)
            self.assertTrue(shutdown["clean"])
        finally:
            host.close()

    def test_host_context_manager(self) -> None:
        with Host.start(config={"id": "ctx-host"}) as host:
            self.assertEqual(host.id, "ctx-host")
            self.assertIsNone(host.local_channel)
            self.assertIn("text", host.status())
            handle = host.handle
        # Handle is dropped after exiting context manager.
        with self.assertRaises(RutisFFIError) as ctx:
            get_ffi().call(handle, "host.status", {})
        self.assertEqual(ctx.exception.code, ERR_INVALID_HANDLE)


class FastEventBusAndServiceTests(unittest.TestCase):
    def test_fast_events_reentrant_off_and_emit(self) -> None:
        with Host.start(config={"id": "fast-ev-host"}) as host:
            emitted = []
            emitted_done = threading.Event()

            def on_audit(payload: bytes) -> None:
                emitted.append(payload)
                emitted_done.set()
                return None

            audit_id = host.on_sync("audit/log", on_audit)
            self.assertGreaterEqual(audit_id, 1)

            holder = {"bail_id": 0}

            def on_auth(payload: bytes) -> bytes:
                host.emit("audit/log", payload)
                host.off(holder["bail_id"])
                return b"ok:" + payload

            bail_id = host.on_sync("auth/check", on_auth)
            holder["bail_id"] = bail_id

            # First bail triggers reentrant emit + self-off and writes into buffer.
            buf = bytearray(64)
            n = host.bail_into("auth/check", b"token", buf)
            self.assertEqual(n, len(b"ok:token"))
            self.assertEqual(bytes(buf[:n]), b"ok:token")

            self.assertTrue(emitted_done.wait(timeout=2.0))
            self.assertEqual(emitted, [b"token"])

            # Listener unregistered itself -> second bail returns None.
            self.assertIsNone(host.bail_into("auth/check", b"token", buf))

            # Explicit BUFFER_TOO_SMALL + auto_grow on bail_into.
            echo_id = host.on_sync("echo/fast", lambda p: b"reply:" + p)
            tiny = bytearray(2)
            with self.assertRaises(RutisFFIError) as ctx:
                host.bail_into("echo/fast", b"12345", tiny)
            self.assertEqual(ctx.exception.code, ERR_BUFFER_TOO_SMALL)
            self.assertEqual(ctx.exception.details["needed"], len(b"reply:12345"))

            n2 = host.bail_into("echo/fast", b"12345", tiny, auto_grow=True)
            self.assertEqual(n2, len(b"reply:12345"))
            self.assertEqual(bytes(tiny[:n2]), b"reply:12345")
            self.assertEqual(host.bail("echo/fast", b"xyz"), b"reply:xyz")

            host.off(echo_id)
            host.off(audit_id)
            with self.assertRaises(RutisFFIError) as bad_off:
                host.off(audit_id)
            self.assertEqual(bad_off.exception.code, ERR_INVALID_PARAMS)

    def test_fast_service_unified_with_host_call_and_status(self) -> None:
        with Host.start(config={"id": "fast-svc-host"}) as host:
            def kv_handler(method: str, payload: bytes) -> bytes:
                if method == "echo":
                    return b"kv:" + payload
                raise ValueError(f"unknown method {method}")

            host.register_service("kv", kv_handler)

            status = host.status()
            self.assertTrue(any(s["name"] == "kv" for s in status["services"]))

            # 1) Fast raw-bytes call.
            self.assertEqual(host.call_service_fast("kv", "echo", b"ping"), b"kv:ping")

            # 2) Zero-alloc call_service_into with BUFFER_TOO_SMALL + auto_grow.
            tiny = bytearray(2)
            with self.assertRaises(RutisFFIError) as ctx:
                host.call_service_into("kv", "echo", b"ping", tiny)
            self.assertEqual(ctx.exception.code, ERR_BUFFER_TOO_SMALL)
            self.assertEqual(ctx.exception.details["needed"], 7)

            n = host.call_service_into("kv", "echo", b"ping", tiny, auto_grow=True)
            self.assertEqual(n, 7)
            self.assertEqual(bytes(tiny[:n]), b"kv:ping")

            # 3) Control-plane JSON host.call hits the same registered service.
            rpc_result = host.call("kv", "echo", ["json-arg"])
            self.assertEqual(rpc_result, 'kv:"json-arg"')

            # Unknown method error propagates cleanly without crashing callback.
            with self.assertRaises(RutisFFIError) as bad_method:
                host.call_service_fast("kv", "missing", b"")
            self.assertEqual(bad_method.exception.code, ERR_REMOTE_THROWN)

            # Unregister removes service from status, fast path, and host.call.
            host.unregister_service("kv")
            status_after = host.status()
            self.assertFalse(any(s["name"] == "kv" for s in status_after["services"]))

            with self.assertRaises(RutisFFIError) as missing_fast:
                host.call_service_fast("kv", "echo", b"ping")
            self.assertEqual(missing_fast.exception.code, ERR_SERVICE_NOT_FOUND)

            with self.assertRaises(RutisFFIError) as missing_rpc:
                host.call("kv", "echo", ["x"])
            self.assertEqual(missing_rpc.exception.code, ERR_SERVICE_NOT_FOUND)


class ConcurrentErrorIsolationTests(unittest.TestCase):
    def test_per_call_error_envelopes_are_isolated_across_threads(self) -> None:
        ffi = get_ffi()
        errors: list[BaseException] = []
        lock = threading.Lock()

        with AbortController() as cancelled:
            cancelled.cancel()
            cancelled_handle = cancelled.handle

            def worker(idx: int) -> None:
                try:
                    for round_idx in range(30):
                        kind = (idx + round_idx) % 5
                        with self.assertRaises(RutisFFIError) as ctx:
                            if kind == 0:
                                ffi.call_raw(GLOBAL_HANDLE, None, "{}")
                            elif kind == 1:
                                ffi.call(GLOBAL_HANDLE, "unknown.op", {})
                            elif kind == 2:
                                ffi.call(GLOBAL_HANDLE, "system.ping", {"unexpected": 1})
                            elif kind == 3:
                                ffi.call(999_999, "host.status", {})
                            else:
                                ffi.call(
                                    GLOBAL_HANDLE,
                                    "system.ping",
                                    {},
                                    abort=cancelled_handle,
                                )
                        err = ctx.exception
                        expected = [
                            ERR_INVALID_PARAMS,
                            ERR_INVALID_OP,
                            ERR_INVALID_PARAMS,
                            ERR_INVALID_HANDLE,
                            ERR_ABORTED,
                        ][kind]
                        self.assertEqual(err.code, expected)
                        self.assertEqual(err.envelope["code"], expected)
                        self.assertIsInstance(err.kind, str)
                        self.assertTrue(len(err.message) > 0)

                    # Also verify mode mismatch error envelope.
                    with self.assertRaises(RutisFFIError) as mode_ctx:
                        ffi.call(1, "host.watch", {})
                    self.assertEqual(mode_ctx.exception.code, ERR_MODE_MISMATCH)
                except BaseException as exc:  # noqa: BLE001
                    with lock:
                        errors.append(exc)

            threads = [threading.Thread(target=worker, args=(i,)) for i in range(8)]
            for t in threads:
                t.start()
            for t in threads:
                t.join(timeout=15.0)
                self.assertFalse(t.is_alive())

        if errors:
            raise errors[0]


if __name__ == "__main__":
    unittest.main()
