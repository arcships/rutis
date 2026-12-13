"""Low-level zero-dependency ctypes bindings for `librutis_ffi` (ABI v1)."""

from __future__ import annotations

import ctypes
import ctypes.util
import json
import os
import sys
import threading
from pathlib import Path
from typing import Any, Callable

ABI_VERSION = 1
GLOBAL_HANDLE = 0
NO_TIMEOUT = (1 << 64) - 1
FAST_OK = 0
FAST_NO_RESULT = 1

ERR_INVALID_OP, ERR_INVALID_PARAMS, ERR_INVALID_HANDLE, ERR_MODE_MISMATCH, ERR_ABORTED = 1001, 1002, 1003, 1004, 1005
ERR_CONFIG_INVALID, ERR_HOST_START_FAILED, ERR_RECONCILE_FAILED, ERR_EDIT_FAILED = 2001, 2002, 2003, 2004
ERR_RELOAD_REFUSED, ERR_SHUTDOWN_TIMEOUT, ERR_HOST_CLOSED = 2005, 2006, 2007
ERR_SERVICE_NOT_FOUND, ERR_NO_METHOD, ERR_BAD_ARGUMENT, ERR_REMOTE_THROWN = 3001, 3002, 3003, 3004
ERR_REENTRANT_CALL, ERR_BUFFER_TOO_SMALL = 3005, 3006
ERR_CHANNEL_CLOSED, ERR_CHANNEL_REJECTED, ERR_HANDSHAKE_FAILED, ERR_SHM_FAILED, ERR_RECV_TIMEOUT = 4001, 4002, 4003, 4004, 4005
ERR_INTERNAL_PANIC, ERR_INTERNAL_ERROR = 5001, 5002


class RutisBytes(ctypes.Structure):
    _fields_ = [("ptr", ctypes.c_void_p), ("len", ctypes.c_size_t), ("cap", ctypes.c_size_t)]


STREAM_CALLBACK = ctypes.CFUNCTYPE(None, ctypes.c_char_p, ctypes.c_void_p)
FAST_EVENT_CALLBACK = ctypes.CFUNCTYPE(
    ctypes.c_int32, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.POINTER(RutisBytes)
)
FAST_SERVICE_CALLBACK = ctypes.CFUNCTYPE(
    ctypes.c_int32, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.POINTER(RutisBytes)
)


class RutisFFIError(Exception):
    """Structured error returned from `rutis-ops` / `rutis-ffi`."""

    def __init__(
        self, code: int, kind: str, message: str, *, retryable: bool = False, details: Any = None, envelope: dict[str, Any] | None = None
    ) -> None:
        super().__init__(f"[{code} {kind}] {message}")
        self.code, self.kind, self.message = code, kind, message
        self.retryable, self.details = retryable, details
        if envelope is not None:
            self.envelope: dict[str, Any] = dict(envelope)
        else:
            self.envelope = {"code": code, "kind": kind, "message": message, "retryable": retryable}
            if details is not None:
                self.envelope["details"] = details

    @classmethod
    def from_envelope(cls, envelope: dict[str, Any]) -> RutisFFIError:
        return cls(
            code=int(envelope.get("code", ERR_INTERNAL_ERROR)),
            kind=str(envelope.get("kind", "internal_error")),
            message=str(envelope.get("message", "")),
            retryable=bool(envelope.get("retryable", False)),
            details=envelope.get("details"),
            envelope=envelope,
        )


def _platform_library_name() -> str:
    if sys.platform == "darwin":
        return "librutis_ffi.dylib"
    return "rutis_ffi.dll" if sys.platform == "win32" else "librutis_ffi.so"


def find_library(path: str | os.PathLike[str] | None = None) -> str:
    """Locate `librutis_ffi` via explicit path, `RUTIS_FFI_LIB`, package dir, or repo `target/`."""
    if path is not None:
        return os.fspath(path)
    env_path = os.environ.get("RUTIS_FFI_LIB")
    if env_path:
        return env_path
    lib_name = _platform_library_name()
    cargo_target = os.environ.get("CARGO_TARGET_DIR")
    if cargo_target:
        for profile in ("release", "debug"):
            candidate = Path(cargo_target) / profile / lib_name
            if candidate.is_file():
                return str(candidate)
    here = Path(__file__).resolve()
    bundled = here.parent / lib_name
    if bundled.is_file():
        return str(bundled)

    roots: list[Path] = []
    seen: set[Path] = set()
    for base in (here.parent, Path.cwd().resolve()):
        for candidate in (base, *base.parents):
            if candidate not in seen:
                seen.add(candidate)
                roots.append(candidate)
    for profile in ("release", "debug"):
        for root in roots:
            candidate = root / "target" / profile / lib_name
            if candidate.is_file():
                return str(candidate)
    return ctypes.util.find_library("rutis_ffi") or lib_name


def as_read_ptr(data: bytes | bytearray | memoryview) -> tuple[int, int, Any]:
    """Return `(addr, length, keepalive)` pointing to contiguous input bytes."""
    if isinstance(data, bytes):
        if not data:
            return 0, 0, None
        c_buf = ctypes.c_char_p(data)
        return int(ctypes.cast(c_buf, ctypes.c_void_p).value or 0), len(data), (data, c_buf)
    if isinstance(data, bytearray):
        if not data:
            return 0, 0, None
        arr = (ctypes.c_uint8 * len(data)).from_buffer(data)
        return ctypes.addressof(arr), len(data), arr
    mv = memoryview(data)
    if mv.ndim != 1 or mv.itemsize != 1 or not mv.c_contiguous or mv.readonly:
        raw = mv.tobytes()
        mv.release()
        return as_read_ptr(raw)
    if not mv:
        mv.release()
        return 0, 0, None
    arr = (ctypes.c_uint8 * len(mv)).from_buffer(mv)
    return ctypes.addressof(arr), len(mv), (mv, arr)


def as_write_view(buf: bytearray | memoryview) -> tuple[int, int, Any]:
    """Return `(addr, capacity, view)` referencing writable caller memory with zero copy."""
    if isinstance(buf, memoryview) and (buf.readonly or buf.ndim != 1 or buf.itemsize != 1 or not buf.c_contiguous):
        raise TypeError("output memoryview must be writable, 1-D, byte-sized, and C-contiguous")
    if not isinstance(buf, (bytearray, memoryview)):
        raise TypeError(f"expected writable bytearray or memoryview, got {type(buf).__name__}")
    cap = len(buf)
    if cap == 0:
        return 0, 0, None
    arr = (ctypes.c_uint8 * cap).from_buffer(buf)
    return ctypes.addressof(arr), cap, arr


def _encode_json_params(params: dict[str, Any] | None, abort: int | None) -> str:
    if abort is None:
        return "{}" if not params else json.dumps(params, separators=(",", ":"))
    payload = dict(params) if params else {}
    payload["__abort"] = str(int(abort))
    return json.dumps(payload, separators=(",", ":"))


def _configure_symbols(lib: ctypes.CDLL) -> None:
    u32, u64, i32 = ctypes.c_uint32, ctypes.c_uint64, ctypes.c_int32
    sz, vp, cp = ctypes.c_size_t, ctypes.c_void_p, ctypes.c_char_p
    p_err, p_sz, p_bytes = ctypes.POINTER(vp), ctypes.POINTER(sz), ctypes.POINTER(RutisBytes)
    specs: list[tuple[str, list[Any], Any]] = [
        ("rutis_abi_version", [], u32),
        ("rutis_manifest_json", [], vp),
        ("rutis_call", [u64, cp, cp, p_err], vp),
        ("rutis_stream_open", [u64, cp, cp, p_err], vp),
        ("rutis_stream_next", [vp, u64, p_err], vp),
        ("rutis_stream_free", [vp], None),
        ("rutis_stream", [u64, cp, cp, STREAM_CALLBACK, vp, p_err], i32),
        ("rutis_channel_send", [u64, vp, sz, p_err], i32),
        ("rutis_channel_send_batch", [u64, vp, sz, p_sz, p_err], i32),
        ("rutis_channel_recv", [u64, u64, p_bytes, p_err], i32),
        ("rutis_channel_recv_into", [u64, u64, vp, sz, p_sz, p_err], i32),
        ("rutis_channel_recv_batch", [u64, u64, sz, sz, p_bytes, p_err], i32),
        ("rutis_channel_try_recv_batch", [u64, sz, sz, p_bytes, p_err], i32),
        ("rutis_fast_on_sync", [u64, cp, FAST_EVENT_CALLBACK, vp, p_err], u64),
        ("rutis_fast_off", [u64, u64, p_err], i32),
        ("rutis_fast_bail_into", [u64, cp, vp, sz, vp, sz, p_sz, p_err], i32),
        ("rutis_fast_emit", [u64, cp, vp, sz, p_err], i32),
        ("rutis_fast_service_register", [u64, cp, FAST_SERVICE_CALLBACK, vp, p_err], i32),
        ("rutis_fast_service_register_methods", [u64, cp, cp, FAST_SERVICE_CALLBACK, vp, p_err], i32),
        ("rutis_fast_service_unregister", [u64, cp, p_err], i32),
        ("rutis_fast_service_call_into", [u64, cp, cp, vp, sz, vp, sz, p_sz, p_err], i32),
        ("rutis_abort", [u64], None),
        ("rutis_drop", [u64], None),
        ("rutis_handle_finalizer", [], vp),
        ("rutis_bytes_alloc", [sz], RutisBytes),
        ("rutis_bytes_free", [RutisBytes], None),
        ("rutis_free_string", [vp], None),
        ("rutis_error_code", [vp], u32),
        ("rutis_error_message", [vp], cp),
        ("rutis_error_json", [vp], cp),
        ("rutis_error_free", [vp], None),
    ]
    for name, argtypes, restype in specs:
        fn = getattr(lib, name)
        fn.argtypes, fn.restype = argtypes, restype


class RutisFFI:
    """Thread-safe wrapper over a loaded `librutis_ffi` shared library."""

    def __init__(self, path: str | os.PathLike[str] | None = None) -> None:
        self.path = find_library(path)
        self._lib = ctypes.CDLL(self.path)
        _configure_symbols(self._lib)
        ver = self.abi_version()
        if ver != ABI_VERSION:
            raise RuntimeError(f"rutis_ffi ABI mismatch: expected {ABI_VERSION}, got {ver}")

    def _take_error(self, err_ptr: ctypes.c_void_p, fallback: str) -> RutisFFIError:
        raw = err_ptr.value
        if not raw:
            return RutisFFIError(ERR_INTERNAL_ERROR, "internal_error", fallback)
        try:
            code = int(self._lib.rutis_error_code(raw))
            msg_b = self._lib.rutis_error_message(raw)
            json_b = self._lib.rutis_error_json(raw)
            message = msg_b.decode("utf-8", errors="replace") if msg_b else fallback
            if json_b:
                try:
                    env = json.loads(json_b.decode("utf-8"))
                    if isinstance(env, dict):
                        return RutisFFIError.from_envelope(env)
                except ValueError:
                    pass
            return RutisFFIError(code, "ffi_error", message)
        finally:
            self._lib.rutis_error_free(raw)

    def _check_rc(self, rc: int, err_ptr: ctypes.c_void_p, fallback: str) -> int:
        if rc < 0:
            raise self._take_error(err_ptr, fallback)
        return rc

    def _take_string(self, ptr: int | None) -> str:
        if not ptr:
            return ""
        try:
            return ctypes.string_at(ptr).decode("utf-8")
        finally:
            self._lib.rutis_free_string(ptr)

    def _take_bytes(self, buf: RutisBytes) -> bytes:
        try:
            return b"" if (not buf.ptr or buf.len == 0) else ctypes.string_at(buf.ptr, buf.len)
        finally:
            self._lib.rutis_bytes_free(buf)

    def _status_op(self, fn: Any, args: tuple[Any, ...], fallback: str) -> int:
        err_ptr = ctypes.c_void_p(0)
        return self._check_rc(int(fn(*args, ctypes.byref(err_ptr))), err_ptr, fallback)

    def _send_op(self, fn: Any, prefix: tuple[Any, ...], data: bytes | bytearray | memoryview, fallback: str) -> None:
        addr, length, keep = as_read_ptr(data)
        try:
            self._status_op(fn, (*prefix, addr, length), fallback)
        finally:
            keep = None

    def _recv_bytes_op(self, fn: Any, args: tuple[Any, ...], fallback: str) -> bytes | None:
        out = RutisBytes()
        err_ptr = ctypes.c_void_p(0)
        rc = self._check_rc(int(fn(*args, ctypes.byref(out), ctypes.byref(err_ptr))), err_ptr, fallback)
        if rc == 1:
            self._lib.rutis_bytes_free(out)
            return None
        return self._take_bytes(out)

    def _into_op(
        self, fn: Any, prefix: tuple[Any, ...], payload: bytes | bytearray | memoryview | None, out_buf: bytearray | memoryview, fallback: str
    ) -> tuple[int, int]:
        in_args: tuple[Any, ...] = ()
        keep = None
        if payload is not None:
            in_addr, in_len, keep = as_read_ptr(payload)
            in_args = (in_addr, in_len)
        out_addr, out_cap, view = as_write_view(out_buf)
        out_len = ctypes.c_size_t(0)
        err_ptr = ctypes.c_void_p(0)
        try:
            rc = int(fn(*prefix, *in_args, out_addr, out_cap, ctypes.byref(out_len), ctypes.byref(err_ptr)))
        finally:
            view = None
            keep = None
        self._check_rc(rc, err_ptr, fallback)
        return rc, int(out_len.value)

    def alloc_and_copy(self, data: bytes | bytearray | memoryview) -> RutisBytes:
        addr, length, keep = as_read_ptr(data)
        try:
            buf = self._lib.rutis_bytes_alloc(length)
            if length > 0 and buf.ptr:
                ctypes.memmove(buf.ptr, addr, length)
            return buf
        finally:
            keep = None

    def abi_version(self) -> int:
        return int(self._lib.rutis_abi_version())

    def manifest(self) -> dict[str, Any]:
        return json.loads(self._take_string(self._lib.rutis_manifest_json()))

    def call_raw(self, handle: int, op: str | None, params_json: str | None) -> str:
        err_ptr = ctypes.c_void_p(0)
        c_op = op.encode("utf-8") if op is not None else None
        c_params = params_json.encode("utf-8") if params_json is not None else None
        ptr = self._lib.rutis_call(handle, c_op, c_params, ctypes.byref(err_ptr))
        if err_ptr.value:
            if ptr:
                self._lib.rutis_free_string(ptr)
            raise self._take_error(err_ptr, f"rutis_call({op}) failed")
        if not ptr:
            raise RutisFFIError(ERR_INTERNAL_ERROR, "internal_error", f"null response for {op}")
        return self._take_string(ptr)

    def call(self, handle: int, op: str, params: dict[str, Any] | None = None, *, abort: int | None = None) -> dict[str, Any]:
        return json.loads(self.call_raw(handle, op, _encode_json_params(params, abort)))

    def stream_open(self, handle: int, op: str, params: dict[str, Any] | None = None, *, abort: int | None = None) -> int:
        err_ptr = ctypes.c_void_p(0)
        ptr = self._lib.rutis_stream_open(handle, op.encode("utf-8"), _encode_json_params(params, abort).encode("utf-8"), ctypes.byref(err_ptr))
        if err_ptr.value or not ptr:
            raise self._take_error(err_ptr, f"rutis_stream_open({op}) failed")
        return int(ptr)

    def stream_next(self, stream_ptr: int, timeout_ms: int = NO_TIMEOUT) -> dict[str, Any] | None:
        err_ptr = ctypes.c_void_p(0)
        ptr = self._lib.rutis_stream_next(stream_ptr, timeout_ms, ctypes.byref(err_ptr))
        if err_ptr.value:
            if ptr:
                self._lib.rutis_free_string(ptr)
            raise self._take_error(err_ptr, "rutis_stream_next failed")
        return None if not ptr else json.loads(self._take_string(ptr))

    def stream_free(self, stream_ptr: int) -> None:
        if stream_ptr:
            self._lib.rutis_stream_free(stream_ptr)

    def stream_push(
        self, handle: int, op: str, params: dict[str, Any] | None, callback: Callable[[dict[str, Any]], None], *, abort: int | None = None
    ) -> None:
        cb_error: list[BaseException] = []

        @STREAM_CALLBACK
        def _trampoline(frame_json: bytes | None, _userdata: int | None) -> None:
            if frame_json and not cb_error:
                try:
                    callback(json.loads(frame_json.decode("utf-8")))
                except BaseException as exc:  # noqa: BLE001
                    cb_error.append(exc)

        err_ptr = ctypes.c_void_p(0)
        rc = int(self._lib.rutis_stream(handle, op.encode("utf-8"), _encode_json_params(params, abort).encode("utf-8"), _trampoline, None, ctypes.byref(err_ptr)))
        if cb_error:
            if err_ptr.value:
                self._lib.rutis_error_free(err_ptr.value)
            raise cb_error[0]
        self._check_rc(rc, err_ptr, f"rutis_stream({op}) failed")

    def channel_send(self, channel: int, data: bytes | bytearray | memoryview) -> None:
        self._send_op(self._lib.rutis_channel_send, (channel,), data, "rutis_channel_send failed")

    def channel_send_batch(self, channel: int, packed: bytes | bytearray | memoryview) -> int:
        addr, length, keep = as_read_ptr(packed)
        out_count = ctypes.c_size_t(0)
        try:
            self._status_op(self._lib.rutis_channel_send_batch, (channel, addr, length, ctypes.byref(out_count)), "rutis_channel_send_batch failed")
        finally:
            keep = None
        return int(out_count.value)

    def channel_recv(self, channel: int, timeout_ms: int = NO_TIMEOUT) -> bytes | None:
        return self._recv_bytes_op(self._lib.rutis_channel_recv, (channel, timeout_ms), "rutis_channel_recv failed")

    def channel_recv_into(self, channel: int, timeout_ms: int, out_buf: bytearray | memoryview) -> tuple[int, int]:
        return self._into_op(self._lib.rutis_channel_recv_into, (channel, timeout_ms), None, out_buf, "rutis_channel_recv_into failed")

    def channel_recv_batch(self, channel: int, timeout_ms: int, max_frames: int, max_bytes: int) -> bytes | None:
        return self._recv_bytes_op(self._lib.rutis_channel_recv_batch, (channel, timeout_ms, max_frames, max_bytes), "rutis_channel_recv_batch failed")

    def channel_try_recv_batch(self, channel: int, max_frames: int, max_bytes: int) -> bytes | None:
        return self._recv_bytes_op(self._lib.rutis_channel_try_recv_batch, (channel, max_frames, max_bytes), "rutis_channel_try_recv_batch failed")

    def fast_on_sync(self, host: int, event: str, cb: Any) -> int:
        err_ptr = ctypes.c_void_p(0)
        listener_id = int(self._lib.rutis_fast_on_sync(host, event.encode("utf-8"), cb, None, ctypes.byref(err_ptr)))
        if listener_id == 0 or err_ptr.value:
            raise self._take_error(err_ptr, f"rutis_fast_on_sync({event}) failed")
        return listener_id

    def fast_off(self, host: int, listener_id: int) -> None:
        self._status_op(self._lib.rutis_fast_off, (host, listener_id), f"rutis_fast_off({listener_id}) failed")

    def fast_bail_into(self, host: int, event: str, payload: bytes | bytearray | memoryview, out_buf: bytearray | memoryview) -> tuple[int, int]:
        return self._into_op(self._lib.rutis_fast_bail_into, (host, event.encode("utf-8")), payload, out_buf, f"rutis_fast_bail_into({event}) failed")

    def fast_emit(self, host: int, event: str, payload: bytes | bytearray | memoryview) -> None:
        self._send_op(self._lib.rutis_fast_emit, (host, event.encode("utf-8")), payload, f"rutis_fast_emit({event}) failed")

    def fast_service_register(self, host: int, service: str, cb: Any, methods: list[str] | None = None) -> None:
        if methods:
            methods_b = json.dumps(list(methods), separators=(",", ":")).encode("utf-8")
            self._status_op(
                self._lib.rutis_fast_service_register_methods,
                (host, service.encode("utf-8"), methods_b, cb, None),
                f"rutis_fast_service_register_methods({service}) failed",
            )
            return
        self._status_op(self._lib.rutis_fast_service_register, (host, service.encode("utf-8"), cb, None), f"rutis_fast_service_register({service}) failed")

    def fast_service_unregister(self, host: int, service: str) -> None:
        self._status_op(self._lib.rutis_fast_service_unregister, (host, service.encode("utf-8")), f"rutis_fast_service_unregister({service}) failed")

    def fast_service_call_into(self, host: int, service: str, method: str, payload: bytes | bytearray | memoryview, out_buf: bytearray | memoryview) -> int:
        _, written = self._into_op(
            self._lib.rutis_fast_service_call_into, (host, service.encode("utf-8"), method.encode("utf-8")), payload, out_buf, f"rutis_fast_service_call_into({service}.{method}) failed"
        )
        return written

    def abort(self, handle: int) -> None:
        if handle:
            self._lib.rutis_abort(handle)

    def drop(self, handle: int) -> None:
        if handle:
            self._lib.rutis_drop(handle)


_DEFAULT_LOCK = threading.Lock()
_DEFAULT_FFI: RutisFFI | None = None


def load_library(path: str | os.PathLike[str] | None = None) -> RutisFFI:
    return RutisFFI(path)


def get_ffi(path: str | os.PathLike[str] | None = None) -> RutisFFI:
    if path is not None:
        return RutisFFI(path)
    global _DEFAULT_FFI
    with _DEFAULT_LOCK:
        if _DEFAULT_FFI is None:
            _DEFAULT_FFI = RutisFFI()
        return _DEFAULT_FFI
