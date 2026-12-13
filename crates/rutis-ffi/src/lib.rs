//! Stable `#[repr(C)]` multi-language FFI adapter over `rutis-ops`.
//!
//! Exposes one unified handle space (`uint64_t`), per-call heap-allocated
//! [`RutisError`] envelopes, schema-driven JSON control-plane operations
//! ([`rutis_call`], [`rutis_stream`], [`rutis_stream_open`]), and zero-JSON
//! batched binary data-plane primitives ([`channel_abi`], [`fast_abi`]).

use std::ffi::{c_char, c_void, CString};
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::ptr;
use std::sync::OnceLock;
use std::time::Duration;

use futures_util::StreamExt;
use rutis_ops::channel::timeout_err;
use rutis_ops::dispatch::Dispatcher;
use rutis_ops::envelope::{codes, OpsError};
use rutis_ops::frame::FrameStream;
use rutis_ops::handle::{Entry, HandleId, Owner};
use rutis_ops::manifest::manifest_json;
use rutis_ops::op::ABI_VERSION;
use tokio::runtime::Runtime;

mod channel_abi;
mod fast_abi;
mod types;

pub use channel_abi::*;
pub use fast_abi::*;
pub use types::{RutisBytes, RutisError};

use types::{
    catch_ffi, clear_err, extract_inline_abort, finish_status, read_c_str_opt, read_c_str_req,
    sanitize_cstring, write_err,
};

static RUNTIME: OnceLock<Runtime> = OnceLock::new();
static DISPATCHER: OnceLock<Dispatcher> = OnceLock::new();

pub(crate) fn runtime() -> &'static Runtime {
    RUNTIME.get_or_init(|| {
        tokio::runtime::Builder::new_multi_thread()
            .enable_all()
            .thread_name("rutis-ffi")
            .build()
            .expect("initialize rutis-ffi multi-thread Tokio runtime")
    })
}

pub(crate) fn dispatcher() -> &'static Dispatcher {
    DISPATCHER.get_or_init(Dispatcher::new)
}

pub(crate) fn block_on_ffi<F: std::future::Future + Send>(fut: F) -> F::Output
where
    F::Output: Send,
{
    let rt = runtime();
    if tokio::runtime::Handle::try_current().is_err() {
        rt.block_on(fut)
    } else {
        std::thread::scope(|scope| scope.spawn(|| rt.block_on(fut)).join().unwrap())
    }
}

/// Opaque pull-mode stream handle opened by [`rutis_stream_open`].
pub struct RutisStream {
    inner: FrameStream,
    ended: bool,
}

pub type RutisStreamCallback = extern "C" fn(frame_json: *const c_char, userdata: *mut c_void);

#[no_mangle]
pub extern "C" fn rutis_abi_version() -> u32 {
    ABI_VERSION
}

/// Return a newly allocated NUL-terminated JSON string containing the canonical
/// `rutis-ops` manifest (`abi_version`, `ops_version`, `digest`, `ops`, `schemas`).
/// Free with [`rutis_free_string`].
#[no_mangle]
pub extern "C" fn rutis_manifest_json() -> *mut c_char {
    sanitize_cstring(manifest_json()).into_raw()
}

/// Execute a unary `rutis-ops` control-plane operation.
///
/// # Safety
/// `op` and `params_json` (if non-null) must point to valid NUL-terminated
/// UTF-8 strings; `out_err` may be null or a valid writable pointer.
#[no_mangle]
pub unsafe extern "C" fn rutis_call(
    handle: u64,
    op: *const c_char,
    params_json: *const c_char,
    out_err: *mut *mut RutisError,
) -> *mut c_char {
    unsafe { clear_err(out_err) };
    let res = catch_ffi(|| {
        let op_str = unsafe { read_c_str_req(op, "op") }?;
        let params_str = unsafe { read_c_str_opt(params_json, "{}") }?;
        let (clean_params, abort) = extract_inline_abort(params_str)?;
        let json = block_on_ffi(dispatcher().call(
            Owner::DEFAULT,
            HandleId(handle),
            op_str,
            &clean_params,
            abort,
        ))?;
        Ok(sanitize_cstring(&json).into_raw())
    });
    match res {
        Ok(ptr) => ptr,
        Err(err) => {
            unsafe { write_err(out_err, err) };
            ptr::null_mut()
        }
    }
}

/// Open a pull-mode server stream (`OpMode::Stream`).
///
/// # Safety
/// `op` and `params_json` (if non-null) must be valid NUL-terminated UTF-8
/// strings; `out_err` may be null or writable.
#[no_mangle]
pub unsafe extern "C" fn rutis_stream_open(
    handle: u64,
    op: *const c_char,
    params_json: *const c_char,
    out_err: *mut *mut RutisError,
) -> *mut RutisStream {
    unsafe { clear_err(out_err) };
    let res = catch_ffi(|| {
        let op_str = unsafe { read_c_str_req(op, "op") }?;
        let params_str = unsafe { read_c_str_opt(params_json, "{}") }?;
        let (clean_params, abort) = extract_inline_abort(params_str)?;
        let _enter = runtime().enter();
        let inner = dispatcher().stream(
            Owner::DEFAULT,
            HandleId(handle),
            op_str,
            &clean_params,
            abort,
        );
        Ok(Box::into_raw(Box::new(RutisStream {
            inner,
            ended: false,
        })))
    });
    match res {
        Ok(ptr) => ptr,
        Err(err) => {
            unsafe { write_err(out_err, err) };
            ptr::null_mut()
        }
    }
}

/// Pull the next JSON [`rutis_ops::frame::StreamFrame`] from `stream`, waiting
/// up to `timeout_ms` (`u64::MAX` blocks indefinitely).
///
/// # Safety
/// `stream` must be a live [`RutisStream`] pointer from [`rutis_stream_open`].
#[no_mangle]
pub unsafe extern "C" fn rutis_stream_next(
    stream: *mut RutisStream,
    timeout_ms: u64,
    out_err: *mut *mut RutisError,
) -> *mut c_char {
    unsafe { clear_err(out_err) };
    let res = catch_ffi(|| {
        let Some(st) = (unsafe { stream.as_mut() }) else {
            return Err(OpsError::invalid_params("null RutisStream pointer"));
        };
        if st.ended {
            return Ok(ptr::null_mut());
        }
        let next_frame = block_on_ffi(async {
            if timeout_ms == u64::MAX {
                Ok(st.inner.next().await)
            } else {
                tokio::time::timeout(Duration::from_millis(timeout_ms), st.inner.next())
                    .await
                    .map_err(|_| timeout_err())
            }
        })?;
        let Some(frame) = next_frame else {
            st.ended = true;
            return Ok(ptr::null_mut());
        };
        if matches!(frame, rutis_ops::frame::StreamFrame::End { .. }) {
            st.ended = true;
        }
        let text = serde_json::to_string(&frame).map_err(|e| {
            OpsError::new(
                codes::INTERNAL_ERROR,
                "serialize_failed",
                e.to_string(),
                false,
                None,
            )
        })?;
        Ok(sanitize_cstring(&text).into_raw())
    });
    match res {
        Ok(ptr) => ptr,
        Err(err) => {
            unsafe { write_err(out_err, err) };
            ptr::null_mut()
        }
    }
}

/// Free a [`RutisStream`] returned by [`rutis_stream_open`].
///
/// # Safety
/// `stream` must be null or a live pointer returned by [`rutis_stream_open`].
#[no_mangle]
pub unsafe extern "C" fn rutis_stream_free(stream: *mut RutisStream) {
    if !stream.is_null() {
        let _ = catch_unwind(AssertUnwindSafe(|| {
            let _enter = runtime().enter();
            drop(unsafe { Box::from_raw(stream) });
        }));
    }
}

/// Run a push-mode stream to completion, invoking `cb(frame_json, userdata)`
/// synchronously for every `event` frame and the terminal `end` frame.
///
/// # Safety
/// `op` and `params_json` (if non-null) must be valid NUL-terminated UTF-8
/// strings; `cb` must remain valid until `rutis_stream` returns.
#[no_mangle]
pub unsafe extern "C" fn rutis_stream(
    handle: u64,
    op: *const c_char,
    params_json: *const c_char,
    cb: RutisStreamCallback,
    userdata: *mut c_void,
    out_err: *mut *mut RutisError,
) -> i32 {
    unsafe { clear_err(out_err) };
    let ud_addr = userdata as usize;
    let res = catch_ffi(move || {
        let op_str = unsafe { read_c_str_req(op, "op") }?;
        let params_str = unsafe { read_c_str_opt(params_json, "{}") }?;
        let (clean_params, abort) = extract_inline_abort(params_str)?;
        block_on_ffi(async move {
            let mut stream = dispatcher().stream(
                Owner::DEFAULT,
                HandleId(handle),
                op_str,
                &clean_params,
                abort,
            );
            while let Some(frame) = stream.next().await {
                if let Ok(json) = serde_json::to_string(&frame) {
                    let c_frame = sanitize_cstring(&json);
                    cb(c_frame.as_ptr(), ud_addr as *mut c_void);
                }
            }
        });
        Ok(0)
    });
    finish_status(res, out_err)
}

/// Cancel an `Abort` handle immediately.
#[no_mangle]
pub extern "C" fn rutis_abort(abort_handle: u64) {
    let _ = catch_unwind(AssertUnwindSafe(|| {
        if let Ok(tok) = dispatcher()
            .registry()
            .get_abort(Owner::DEFAULT, HandleId(abort_handle))
        {
            tok.cancel();
        }
    }));
}

/// Idempotently release any owned handle (`Host`, `Channel`, or `Abort`).
///
/// Dropping a `Host` handle whose `host.shutdown` has not yet completed
/// synchronously shuts the host down and terminates its runtime processes
/// before returning so child processes are never leaked.
#[no_mangle]
pub extern "C" fn rutis_drop(handle: u64) {
    let _ = catch_unwind(AssertUnwindSafe(|| {
        let entry = dispatcher()
            .registry()
            .drop_handle(Owner::DEFAULT, HandleId(handle));
        if let Some(Entry::Host(host)) = &entry {
            if !host.is_shut_down() {
                block_on_ffi(host.shutdown_for_drop());
            }
        }
        let _enter = runtime().enter();
        drop(entry);
    }));
}

extern "C" fn handle_finalizer_trampoline(raw_handle: *mut c_void) {
    rutis_drop(raw_handle as usize as u64);
}

/// Return a C function pointer `void (*)(void *)` for GC native finalizers.
#[no_mangle]
pub extern "C" fn rutis_handle_finalizer() -> extern "C" fn(*mut c_void) {
    handle_finalizer_trampoline
}

/// Allocate a zero-initialized [`RutisBytes`] buffer of `len` bytes.
#[no_mangle]
pub extern "C" fn rutis_bytes_alloc(len: usize) -> RutisBytes {
    if len == 0 {
        RutisBytes::EMPTY
    } else {
        RutisBytes::from_vec(vec![0u8; len])
    }
}

/// Free a [`RutisBytes`] buffer returned by `rutis-ffi` or [`rutis_bytes_alloc`].
///
/// # Safety
/// `buf` must be `RutisBytes::EMPTY` or an un-freed buffer allocated by `rutis-ffi`.
#[no_mangle]
pub unsafe extern "C" fn rutis_bytes_free(buf: RutisBytes) {
    let _ = unsafe { buf.into_vec() };
}

/// Pointer-based variant of [`rutis_bytes_alloc`] for FFI layers that avoid
/// passing or returning 24-byte structs by value (`bun:ffi`, `purego`, JNA).
///
/// # Safety
/// `out` may be null (no-op) or a valid writable [`RutisBytes`] pointer.
#[no_mangle]
pub unsafe extern "C" fn rutis_bytes_alloc_into(len: usize, out: *mut RutisBytes) {
    if let Some(dst) = unsafe { out.as_mut() } {
        *dst = rutis_bytes_alloc(len);
    }
}

/// Pointer-based variant of [`rutis_bytes_free`]; zeroes `*buf` to
/// [`RutisBytes::EMPTY`] after freeing so repeated calls are idempotent.
///
/// # Safety
/// `buf` may be null or point to a valid [`RutisBytes`] buffer.
#[no_mangle]
pub unsafe extern "C" fn rutis_bytes_free_ptr(buf: *mut RutisBytes) {
    if let Some(slot) = unsafe { buf.as_mut() } {
        let owned = std::mem::replace(slot, RutisBytes::EMPTY);
        let _ = unsafe { owned.into_vec() };
    }
}

/// Free a NUL-terminated string returned by `rutis-ffi`.
///
/// # Safety
/// `ptr` must be null or returned by a `rutis-ffi` string-allocating function.
#[no_mangle]
pub unsafe extern "C" fn rutis_free_string(ptr: *mut c_char) {
    if !ptr.is_null() {
        let _ = unsafe { CString::from_raw(ptr) };
    }
}

/// Read the numeric error code (`1001..=5999`) from `err` (`0` if `err` is null).
///
/// # Safety
/// `err` must be null or a live [`RutisError`] pointer.
#[no_mangle]
pub unsafe extern "C" fn rutis_error_code(err: *const RutisError) -> u32 {
    unsafe { err.as_ref() }.map_or(0, |e| e.code)
}

/// Borrow the NUL-terminated human-readable message of `err`.
///
/// # Safety
/// `err` must be null or a live [`RutisError`] pointer.
#[no_mangle]
pub unsafe extern "C" fn rutis_error_message(err: *const RutisError) -> *const c_char {
    static EMPTY: &[u8] = b"\0";
    unsafe { err.as_ref() }.map_or(EMPTY.as_ptr().cast(), |e| e.message.as_ptr())
}

/// Borrow the NUL-terminated JSON [`rutis_ops::envelope::ErrorEnvelope`] of `err`.
///
/// # Safety
/// `err` must be null or a live [`RutisError`] pointer.
#[no_mangle]
pub unsafe extern "C" fn rutis_error_json(err: *const RutisError) -> *const c_char {
    static EMPTY: &[u8] = b"\0";
    unsafe { err.as_ref() }.map_or(EMPTY.as_ptr().cast(), |e| e.json.as_ptr())
}

/// Free a [`RutisError`] returned through `out_err`.
///
/// # Safety
/// `err` must be null or an un-freed [`RutisError`] pointer.
#[no_mangle]
pub unsafe extern "C" fn rutis_error_free(err: *mut RutisError) {
    if !err.is_null() {
        drop(unsafe { Box::from_raw(err) });
    }
}
