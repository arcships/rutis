"""Idiomatic Python bindings for embedded `rutis` Hosts, batched native binary
channels, and in-process EventBus / HostDispatch fast paths."""

from __future__ import annotations

import contextlib
import ctypes
import os
import struct
import threading
from typing import Any, Callable, Iterable

from ._ffi import (
    ABI_VERSION, ERR_BUFFER_TOO_SMALL, FAST_EVENT_CALLBACK, FAST_NO_RESULT, FAST_OK,
    FAST_SERVICE_CALLBACK, GLOBAL_HANDLE, NO_TIMEOUT, RutisFFI, RutisFFIError, get_ffi,
)
from .channel import MAX_MESSAGE

__all__ = [
    "ABI_VERSION", "AbortController", "Host", "NativeChannel", "RutisFFIError",
    "WatchStream", "abi_version", "manifest", "pack_batch", "ping", "unpack_batch",
]

_U32_LE = struct.Struct("<I")
_DEFAULT_MAX_BATCH_FRAMES, _DEFAULT_MAX_BATCH_BYTES = 64, 8 << 20


def abi_version(*, ffi: RutisFFI | None = None) -> int:
    return (ffi or get_ffi()).abi_version()


def manifest(*, ffi: RutisFFI | None = None) -> dict[str, Any]:
    return (ffi or get_ffi()).manifest()


def ping(*, ffi: RutisFFI | None = None) -> dict[str, Any]:
    return (ffi or get_ffi()).call(GLOBAL_HANDLE, "system.ping", {})


def pack_batch(frames: Iterable[bytes | bytearray | memoryview]) -> bytes:
    """Encode binary frames into contiguous `[u32_le len][bytes]...` format."""
    if isinstance(frames, (bytes, bytearray, memoryview)):
        raise TypeError("frames must be an iterable of byte frames, not a single bytes object")
    items = [f if isinstance(f, (bytes, bytearray)) else bytes(f) for f in frames]
    out, pos = bytearray(sum(4 + len(f) for f in items)), 0
    for frame in items:
        n = len(frame)
        if n > 0xFFFFFFFF:
            raise ValueError(f"frame length {n} exceeds u32 maximum")
        _U32_LE.pack_into(out, pos, n)
        pos += 4
        if n:
            out[pos : pos + n] = frame
            pos += n
    return bytes(out)


def unpack_batch(packed: bytes | bytearray | memoryview) -> list[bytes]:
    """Decode a `[u32_le len][bytes]...` buffer into a list of byte frames."""
    with memoryview(packed) as mv:
        total, pos, out = len(mv), 0, []
        while pos < total:
            if total - pos < 4:
                raise ValueError("truncated u32 frame header in packed batch")
            n = _U32_LE.unpack_from(mv, pos)[0]
            pos += 4
            if total - pos < n:
                raise ValueError(f"truncated frame payload: expected {n}, remaining {total - pos}")
            out.append(bytes(mv[pos : pos + n]))
            pos += n
        return out


def _resolve_timeout(timeout_ms: int | None) -> int:
    if timeout_ms is None:
        return NO_TIMEOUT
    if timeout_ms < 0:
        raise ValueError("timeout_ms must be non-negative")
    return int(timeout_ms)


def _resolve_abort(abort: AbortController | int | None) -> int | None:
    return None if abort is None else (abort.handle if isinstance(abort, AbortController) else int(abort))


def _retry_into(buf: bytearray | memoryview, auto_grow: bool, call: Callable[[], Any]) -> Any:
    while True:
        try:
            return call()
        except RutisFFIError as exc:
            if auto_grow and exc.code == ERR_BUFFER_TOO_SMALL:
                if not isinstance(buf, bytearray):
                    raise TypeError("auto_grow=True requires a mutable bytearray buffer") from exc
                needed = int((exc.details or {}).get("needed", 0))
                if needed > len(buf):
                    buf.extend(b"\x00" * (needed - len(buf)))
                    continue
            raise


class _OwnedHandle:
    def __init__(self, handle: int, ffi: RutisFFI) -> None:
        self._ffi, self._handle = ffi, int(handle)

    @property
    def handle(self) -> int:
        return self._handle

    def _release(self, handle: int) -> None:
        self._ffi.drop(handle)

    def drop(self) -> None:
        handle = self._handle
        if handle:
            self._handle = 0
            self._release(handle)

    def __enter__(self) -> Any:
        return self

    def __exit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        self.drop()

    def __del__(self) -> None:
        with contextlib.suppress(Exception):
            self.drop()


class AbortController(_OwnedHandle):
    """Cancellation token handle backed by `abort.create` and `rutis_abort`."""

    def __init__(self, *, ffi: RutisFFI | None = None) -> None:
        bound = ffi or get_ffi()
        super().__init__(int(bound.call(GLOBAL_HANDLE, "abort.create", {})["abort"]), bound)
        self.cancelled = False

    def cancel(self) -> None:
        self.cancelled = True
        if self._handle:
            self._ffi.abort(self._handle)

    abort = cancel
    close = _OwnedHandle.drop


class NativeChannel(_OwnedHandle):
    """Full-duplex binary channel backed by `rutis-ffi` (`memory` or POSIX `shm`)."""

    def __init__(self, handle: int, *, ffi: RutisFFI | None = None, max_message: int = MAX_MESSAGE) -> None:
        super().__init__(handle, ffi or get_ffi())
        self.max_message, self._closed = max_message, False

    @classmethod
    def _pair(cls, op: str, params: dict[str, Any], ffi: RutisFFI | None) -> tuple[NativeChannel, NativeChannel]:
        bound = ffi or get_ffi()
        res = bound.call(GLOBAL_HANDLE, op, params)
        return cls(int(res["left"]), ffi=bound), cls(int(res["right"]), ffi=bound)

    @classmethod
    def memory_pair(cls, *, ffi: RutisFFI | None = None) -> tuple[NativeChannel, NativeChannel]:
        return cls._pair("channel.memoryPair", {}, ffi)

    @classmethod
    def shm_pair(cls, ring_capacity: int | None = None, *, ffi: RutisFFI | None = None) -> tuple[NativeChannel, NativeChannel]:
        return cls._pair("channel.shmPair", {"ringCapacity": int(ring_capacity)} if ring_capacity is not None else {}, ffi)

    @classmethod
    def shm_create(cls, ring_capacity: int | None = None, *, ffi: RutisFFI | None = None) -> tuple[NativeChannel, dict[str, int]]:
        bound = ffi or get_ffi()
        res = bound.call(GLOBAL_HANDLE, "channel.shmCreate", {"ringCapacity": int(ring_capacity)} if ring_capacity is not None else {})
        return cls(int(res["hostChannel"]), ffi=bound), {k: int(res[k]) for k in ("shmFd", "peerSendWakeFd", "peerRecvWakeFd")}

    @classmethod
    def shm_attach(cls, shm_fd: int, send_wake_fd: int, recv_wake_fd: int, *, ffi: RutisFFI | None = None) -> NativeChannel:
        bound = ffi or get_ffi()
        req = {"shmFd": int(shm_fd), "sendWakeFd": int(send_wake_fd), "recvWakeFd": int(recv_wake_fd)}
        return cls(int(bound.call(GLOBAL_HANDLE, "channel.shmAttach", req)["channel"]), ffi=bound)

    @property
    def closed(self) -> bool:
        return self._closed or not self._handle

    def send(self, frame: bytes | bytearray | memoryview) -> None:
        self._ffi.channel_send(self._handle, frame)

    def send_batch(self, frames: Iterable[bytes | bytearray | memoryview]) -> int:
        return self._ffi.channel_send_batch(self._handle, pack_batch(frames))

    def recv(self, timeout_ms: int | None = None) -> bytes | None:
        return self._ffi.channel_recv(self._handle, _resolve_timeout(timeout_ms))

    def recv_into(self, out: bytearray | memoryview, timeout_ms: int | None = None, *, auto_grow: bool = False) -> int | None:
        limit = _resolve_timeout(timeout_ms)
        rc, written = _retry_into(out, auto_grow, lambda: self._ffi.channel_recv_into(self._handle, limit, out))
        return None if rc == 1 else written

    def recv_batch(self, timeout_ms: int | None = None, *, max_frames: int = _DEFAULT_MAX_BATCH_FRAMES, max_bytes: int = _DEFAULT_MAX_BATCH_BYTES) -> list[bytes] | None:
        packed = self._ffi.channel_recv_batch(self._handle, _resolve_timeout(timeout_ms), max_frames, max_bytes)
        return None if packed is None else unpack_batch(packed)

    def try_recv_batch(self, *, max_frames: int = _DEFAULT_MAX_BATCH_FRAMES, max_bytes: int = _DEFAULT_MAX_BATCH_BYTES) -> list[bytes] | None:
        packed = self._ffi.channel_try_recv_batch(self._handle, max_frames, max_bytes)
        return None if packed is None else unpack_batch(packed)

    def close(self, kind: str = "done", reason: str | None = None) -> None:
        self._closed = True
        if self._handle:
            self._ffi.call(self._handle, "channel.close", {"kind": kind, **({"reason": reason} if reason is not None else {})})

    def drop(self) -> None:
        self._closed = True
        super().drop()

    def __exit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        with contextlib.suppress(RutisFFIError):
            if self._handle and not self._closed:
                self.close("done")
        self.drop()


class WatchStream(_OwnedHandle):
    """Pull-mode iterator over live `host.watch` lifecycle events."""

    def __init__(self, ffi: RutisFFI, stream_ptr: int, *, timeout_ms: int | None = None, raw_frames: bool = False) -> None:
        super().__init__(stream_ptr, ffi)
        self._timeout_ms, self._raw_frames = timeout_ms, raw_frames
        self.outcome = self.last_seq = self.error = None

    def _release(self, handle: int) -> None:
        self._ffi.stream_free(handle)

    close = _OwnedHandle.drop

    def next_frame(self, timeout_ms: int | None = None) -> dict[str, Any] | None:
        if not self._handle:
            return None
        frame = self._ffi.stream_next(self._handle, _resolve_timeout(self._timeout_ms if timeout_ms is None else timeout_ms))
        if frame is None:
            self.close()
            return None
        if "seq" in frame:
            self.last_seq = int(frame["seq"])
        if frame.get("type") == "end":
            self.outcome, self.error = frame.get("outcome"), frame.get("error")
            self.close()
        return frame

    def __iter__(self) -> WatchStream:
        return self

    def __next__(self) -> dict[str, Any]:
        frame = self.next_frame()
        if frame is None:
            raise StopIteration
        if self._raw_frames:
            return frame
        if frame.get("type") == "end":
            if frame.get("outcome") == "errored" and isinstance(frame.get("error"), dict):
                raise RutisFFIError.from_envelope(frame["error"])
            raise StopIteration
        return frame.get("data", {})


class Host(_OwnedHandle):
    """Embedded in-process `rutis` Host backed by `librutis_ffi`."""

    def __init__(self, handle: int, *, host_id: str, local_channel: NativeChannel | None, listening: list[dict[str, str]], warnings: list[str], ffi: RutisFFI) -> None:
        super().__init__(handle, ffi)
        self.id, self.local_channel, self.listening, self.warnings = host_id, local_channel, listening, warnings
        self._shut_down, self._cb_lock, self._cb_depth = False, threading.Lock(), 0
        self._event_callbacks: dict[int, Any] = {}
        self._service_callbacks: dict[str, Any] = {}
        self._retired_callbacks: list[Any] = []

    @classmethod
    def start(
        cls, *, config: dict[str, Any] | None = None, config_path: str | os.PathLike[str] | None = None,
        local_runtime: dict[str, Any] | str | None = None, transport: str = "memory",
        shm_ring_capacity: int | None = None, persist_edits: bool = False,
        abort: AbortController | int | None = None, ffi: RutisFFI | None = None,
    ) -> Host:
        bound = ffi or get_ffi()
        req: dict[str, Any] = {"transport": transport, "persistEdits": persist_edits}
        for key, val in (("config", config), ("configPath", os.fspath(config_path) if config_path is not None else None), ("shmRingCapacity", int(shm_ring_capacity) if shm_ring_capacity is not None else None)):
            if val is not None:
                req[key] = val
        if local_runtime is not None:
            spec = {"name": local_runtime} if isinstance(local_runtime, str) else dict(local_runtime)
            if "npm_default" in spec and "npmDefault" not in spec:
                spec["npmDefault"] = spec.pop("npm_default")
            req["localRuntime"] = spec
        res = bound.call(GLOBAL_HANDLE, "host.start", req, abort=_resolve_abort(abort))
        raw_local = res.get("localChannel")
        local_ch = NativeChannel(int(raw_local), ffi=bound) if raw_local is not None else None
        return cls(int(res["host"]), host_id=str(res["id"]), local_channel=local_ch, listening=list(res.get("listening", [])), warnings=list(res.get("warnings", [])), ffi=bound)

    def _op(self, op: str, params: dict[str, Any], abort: AbortController | int | None) -> dict[str, Any]:
        return self._ffi.call(self._handle, op, params, abort=_resolve_abort(abort))

    def wait_ready(self, timeout_ms: int | None = None, *, abort: AbortController | int | None = None) -> dict[str, Any]:
        return self._op("host.waitReady", {"timeoutMs": int(timeout_ms)} if timeout_ms is not None else {}, abort)

    def reconcile(self, rows: list[dict[str, Any]] | None = None, *, layers: list[dict[str, Any]] | None = None, editable_layer: str | None = None, abort: AbortController | int | None = None) -> dict[str, Any]:
        return self._op("host.reconcile", {k: v for k, v in (("rows", rows), ("layers", layers), ("editableLayer", editable_layer)) if v is not None}, abort)

    def edit(self, action_or_request: str | dict[str, Any], /, *, abort: AbortController | int | None = None, **kwargs: Any) -> dict[str, Any]:
        return self._op("host.edit", {**action_or_request, **kwargs} if isinstance(action_or_request, dict) else {"action": action_or_request, **kwargs}, abort)

    def reload(self, config: dict[str, Any], *, abort: AbortController | int | None = None) -> dict[str, Any]:
        return self._op("host.reload", {"config": config}, abort)

    def status(self, *, abort: AbortController | int | None = None) -> dict[str, Any]:
        return self._op("host.status", {}, abort)

    def entries(self, entry_id: str | None = None, *, abort: AbortController | int | None = None) -> dict[str, Any]:
        return self._op("host.entries", {"id": entry_id} if entry_id is not None else {}, abort)

    def diagnostics(self, *, include_observability: bool = False, include_sites: bool = False, abort: AbortController | int | None = None) -> dict[str, Any]:
        return self._op("host.diagnostics", {"includeObservability": bool(include_observability), "includeSites": bool(include_sites)}, abort)

    def check(self, rows: list[dict[str, Any]], *, abort: AbortController | int | None = None) -> dict[str, Any]:
        return self._op("host.check", {"rows": rows}, abort)

    def open_channel(self, *, transport: str = "memory", shm_ring_capacity: int | None = None, abort: AbortController | int | None = None) -> NativeChannel:
        params: dict[str, Any] = {"transport": transport, **({"shmRingCapacity": int(shm_ring_capacity)} if shm_ring_capacity is not None else {})}
        return NativeChannel(int(self._op("host.openChannel", params, abort)["channel"]), ffi=self._ffi)

    def call(self, service: str, method: str, args: list[Any] | tuple[Any, ...] = (), *, abort: AbortController | int | None = None) -> Any:
        return self._op("host.call", {"service": service, "method": method, "args": list(args)}, abort).get("result")

    def watch(self, *, loader: bool = True, services: bool = False, fibers: bool = False, errors: bool = True, abort: AbortController | int | None = None, timeout_ms: int | None = None, raw_frames: bool = False) -> WatchStream:
        params = {"loader": bool(loader), "services": bool(services), "fibers": bool(fibers), "errors": bool(errors)}
        return WatchStream(self._ffi, self._ffi.stream_open(self._handle, "host.watch", params, abort=_resolve_abort(abort)), timeout_ms=timeout_ms, raw_frames=raw_frames)

    def shutdown(self, *, deadline_ms: int | None = None, kill_processes: bool = False, abort: AbortController | int | None = None) -> dict[str, Any]:
        res = self._op("host.shutdown", {"killProcesses": bool(kill_processes), **({"deadlineMs": int(deadline_ms)} if deadline_ms is not None else {})}, abort)
        if res.get("clean") or kill_processes:
            self._shut_down = True
        return res

    def _retire_locked(self, cb: Any = None) -> None:
        if cb is not None and self._cb_depth > 0:
            self._retired_callbacks.append(cb)
        elif self._cb_depth == 0 and self._retired_callbacks:
            self._retired_callbacks.clear()

    def on_sync(self, event: str, callback: Callable[[bytes], bytes | bytearray | memoryview | None]) -> int:
        with self._cb_lock:
            self._retire_locked()
        ffi = self._ffi

        @FAST_EVENT_CALLBACK
        def _trampoline(p_ptr: int | None, p_len: int, _ud: int | None, out_res: Any) -> int:
            with self._cb_lock:
                self._cb_depth += 1
            try:
                result = callback(b"" if p_len == 0 or not p_ptr else ctypes.string_at(p_ptr, p_len))
                if result is None:
                    return FAST_NO_RESULT
                out_res[0] = ffi.alloc_and_copy(result)
                return FAST_OK
            except Exception:
                return -1
            finally:
                with self._cb_lock:
                    self._cb_depth -= 1

        listener_id = ffi.fast_on_sync(self._handle, event, _trampoline)
        with self._cb_lock:
            self._event_callbacks[listener_id] = _trampoline
        return listener_id

    def off(self, listener_id: int) -> None:
        self._ffi.fast_off(self._handle, listener_id)
        with self._cb_lock:
            self._retire_locked(self._event_callbacks.pop(listener_id, None))

    def bail_into(self, event: str, payload: bytes | bytearray | memoryview, out: bytearray | memoryview, *, auto_grow: bool = False) -> int | None:
        with self._cb_lock:
            self._retire_locked()
        rc, written = _retry_into(out, auto_grow, lambda: self._ffi.fast_bail_into(self._handle, event, payload, out))
        return None if rc == 1 else written

    def bail(self, event: str, payload: bytes | bytearray | memoryview = b"", *, initial_cap: int = 1024) -> bytes | None:
        buf = bytearray(max(initial_cap, 1))
        written = self.bail_into(event, payload, buf, auto_grow=True)
        return None if written is None else bytes(buf[:written])

    def emit(self, event: str, payload: bytes | bytearray | memoryview = b"") -> None:
        self._ffi.fast_emit(self._handle, event, payload)

    def register_service(
        self,
        service: str,
        handler: Callable[[str, bytes], bytes | bytearray | memoryview],
        *,
        methods: Sequence[str] | None = None,
    ) -> None:
        with self._cb_lock:
            self._retire_locked()
        ffi = self._ffi

        @FAST_SERVICE_CALLBACK
        def _trampoline(m_ptr: int | None, m_len: int, p_ptr: int | None, p_len: int, _ud: int | None, out_res: Any) -> int:
            with self._cb_lock:
                self._cb_depth += 1
            try:
                method = "" if m_len == 0 or not m_ptr else ctypes.string_at(m_ptr, m_len).decode("utf-8")
                data = b"" if p_len == 0 or not p_ptr else ctypes.string_at(p_ptr, p_len)
                out_res[0] = ffi.alloc_and_copy(handler(method, data))
                return FAST_OK
            except Exception:
                return -1
            finally:
                with self._cb_lock:
                    self._cb_depth -= 1

        ffi.fast_service_register(
            self._handle,
            service,
            _trampoline,
            list(methods) if methods is not None else None,
        )
        with self._cb_lock:
            self._retire_locked(self._service_callbacks.get(service))
            self._service_callbacks[service] = _trampoline

    def unregister_service(self, service: str) -> None:
        self._ffi.fast_service_unregister(self._handle, service)
        with self._cb_lock:
            self._retire_locked(self._service_callbacks.pop(service, None))

    def call_service_into(self, service: str, method: str, payload: bytes | bytearray | memoryview, out: bytearray | memoryview, *, auto_grow: bool = False) -> int:
        with self._cb_lock:
            self._retire_locked()
        return _retry_into(out, auto_grow, lambda: self._ffi.fast_service_call_into(self._handle, service, method, payload, out))

    def call_service_fast(self, service: str, method: str, payload: bytes | bytearray | memoryview = b"", *, initial_cap: int = 1024) -> bytes:
        buf = bytearray(max(initial_cap, 1))
        return bytes(buf[: self.call_service_into(service, method, payload, buf, auto_grow=True)])

    def drop(self) -> None:
        if self.local_channel is not None:
            with contextlib.suppress(RutisFFIError):
                if not self.local_channel.closed:
                    self.local_channel.close("done")
            self.local_channel.drop()
        if self._handle and not self._shut_down:
            with contextlib.suppress(RutisFFIError):
                self.shutdown(deadline_ms=5000, kill_processes=True)
        super().drop()
        with self._cb_lock:
            self._event_callbacks.clear()
            self._service_callbacks.clear()
            self._retired_callbacks.clear()

    def close(self) -> None:
        self.drop()

    def __exit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        self.drop()
