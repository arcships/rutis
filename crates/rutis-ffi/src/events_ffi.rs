//! In-process EventBus C-ABI functions routed directly through `rutis::EventBus`.

use std::ffi::c_void;
use std::future::Future;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::ptr;
use std::sync::atomic::Ordering;
use std::sync::Arc;
use std::task::{Context, Poll, Waker};

use rutis::events::SyncCall;
use rutis::internal::CtxInternal;
use rutis::Event;
use serde::{Deserialize, Serialize};

use crate::{
    catch_ffi_status, clear_last_error, drain_if_outermost, drain_reentrant_work, in_tokio_context,
    push_reentrant_task, read_bytes, read_utf8, run_future, rutis_buf_free, set_last_error,
    CallGuard, RutisBuf, RutisRuntime, SendPtr, RUTIS_ERR_BUFFER_TOO_SMALL, RUTIS_ERR_INVALID,
    RUTIS_ERR_NULL, RUTIS_ERR_RUNTIME, RUTIS_NO_RESULT, RUTIS_OK,
};

pub type RutisEventCb = extern "C" fn(
    payload: *const u8,
    payload_len: usize,
    user_data: *mut c_void,
    out_result: *mut RutisBuf,
) -> i32;

#[derive(Clone, Debug, Serialize, Deserialize)]
struct RawEvent(Vec<u8>);

#[derive(Clone, Debug, Serialize, Deserialize)]
struct RawValue(Vec<u8>);

impl Event for RawEvent {
    const NAME: &'static str = "";
    type Value = RawValue;
}

/// Register a synchronous event listener on `rt`'s [`rutis::EventBus`].
///
/// # Safety
/// `rt` must be a live [`RutisRuntime`], `name` valid UTF-8 for `name_len`
/// bytes, and `user_data` valid for as long as the listener remains registered.
#[no_mangle]
pub unsafe extern "C" fn rutis_on_sync(
    rt: *mut RutisRuntime,
    name: *const u8,
    name_len: usize,
    cb: Option<RutisEventCb>,
    user_data: *mut c_void,
) -> u64 {
    match catch_unwind(AssertUnwindSafe(|| {
        clear_last_error();
        let Ok(guard) = (unsafe { CallGuard::enter(rt) }) else {
            return 0;
        };
        let rt = guard.rt();
        let Some(cb) = cb else {
            set_last_error("null callback");
            return 0;
        };
        let Ok(name) = (unsafe { read_utf8(name, name_len) }) else {
            return 0;
        };
        let ud = SendPtr(user_data);
        let disposer = {
            let _enter = rt.tokio.enter();
            rt.ctx.listen::<RawEvent>().name(name).on_sync(
                move |ev: Arc<RawEvent>, _: SyncCall<'_, RawEvent>| {
                    let mut out = RutisBuf::EMPTY;
                    let status = cb(ev.0.as_ptr(), ev.0.len(), ud.as_ptr(), &mut out);
                    match status {
                        RUTIS_OK => {
                            let bytes = unsafe { out.into_vec() };
                            Ok(Some(RawValue(bytes)))
                        }
                        RUTIS_NO_RESULT => {
                            if !out.ptr.is_null() {
                                unsafe { rutis_buf_free(out) };
                            }
                            Ok(None)
                        }
                        code => {
                            if !out.ptr.is_null() {
                                unsafe { rutis_buf_free(out) };
                            }
                            Err(rutis::Error::msg(format!(
                                "FFI listener error (status {code})"
                            )))
                        }
                    }
                },
            )
        };
        match disposer {
            Ok(d) => {
                let id = rt.next_id.fetch_add(1, Ordering::Relaxed);
                rt.listeners.lock().unwrap().insert(id, d);
                id
            }
            Err(e) => {
                set_last_error(e.to_string());
                0
            }
        }
    })) {
        Ok(id) => id,
        Err(_) => {
            set_last_error("unexpected Rust panic in rutis_on_sync");
            0
        }
    }
}

/// Unregister a listener returned by [`rutis_on_sync`].
///
/// Safe to call reentrantly from inside an active FFI callback: withdrawal from
/// the event bus table happens immediately on the calling thread, and any
/// remaining async cleanup is polled inline or drained before the outermost
/// FFI dispatch returns.
///
/// # Safety
/// `rt` must be a live [`RutisRuntime`].
#[no_mangle]
pub unsafe extern "C" fn rutis_off(rt: *mut RutisRuntime, listener_id: u64) -> i32 {
    catch_ffi_status(|| {
        clear_last_error();
        let guard = match unsafe { CallGuard::enter(rt) } {
            Ok(g) => g,
            Err(code) => return code,
        };
        let rt = guard.rt();
        let Some(disposer) = rt.listeners.lock().unwrap().remove(&listener_id) else {
            set_last_error(format!("unknown listener id {listener_id}"));
            return RUTIS_ERR_INVALID;
        };
        let fut = disposer.dispose();
        if in_tokio_context() {
            let mut fut = Box::pin(fut);
            let mut cx = Context::from_waker(Waker::noop());
            match fut.as_mut().poll(&mut cx) {
                Poll::Ready(Ok(())) => RUTIS_OK,
                Poll::Ready(Err(e)) => {
                    set_last_error(e.to_string());
                    RUTIS_ERR_RUNTIME
                }
                Poll::Pending => {
                    let handle = rt.tokio.spawn(async move {
                        let _ = fut.await;
                    });
                    push_reentrant_task(rt, handle);
                    RUTIS_OK
                }
            }
        } else {
            let res = rt.tokio.block_on(async {
                let res = fut.await;
                drain_reentrant_work(rt).await;
                res
            });
            match res {
                Ok(()) => RUTIS_OK,
                Err(e) => {
                    set_last_error(e.to_string());
                    RUTIS_ERR_RUNTIME
                }
            }
        }
    })
}

/// Emit a raw binary event through `rt`'s [`rutis::EventBus`].
///
/// When called reentrantly from inside a listener callback, enqueues the emit
/// onto `rt`'s FIFO queue without nesting `block_on` and schedules its
/// completion to be drained before the outermost FFI dispatch returns.
///
/// # Safety
/// `rt` must be a live [`RutisRuntime`]; `name`/`payload` must be readable for
/// their given byte lengths.
#[no_mangle]
pub unsafe extern "C" fn rutis_emit_raw(
    rt: *mut RutisRuntime,
    name: *const u8,
    name_len: usize,
    payload: *const u8,
    payload_len: usize,
) -> i32 {
    catch_ffi_status(|| {
        let guard = match unsafe { CallGuard::enter(rt) } {
            Ok(g) => g,
            Err(code) => return code,
        };
        let rt = guard.rt();
        let name = match unsafe { read_utf8(name, name_len) } {
            Ok(s) => s,
            Err(code) => return code,
        };
        let bytes = match unsafe { read_bytes(payload, payload_len) } {
            Ok(b) => b,
            Err(code) => return code,
        };
        if in_tokio_context() {
            match rt.ctx.named(name).emit(RawEvent(bytes.to_vec())) {
                Ok(()) => {
                    // Schedule a fence task after the worker on the current-thread
                    // runtime so the outermost FFI call drains the reentrant emit
                    // before returning to the caller.
                    let handle = rt.tokio.spawn(async {
                        tokio::task::yield_now().await;
                    });
                    push_reentrant_task(rt, handle);
                    RUTIS_OK
                }
                Err(e) => {
                    set_last_error(e.to_string());
                    RUTIS_ERR_RUNTIME
                }
            }
        } else {
            let d = rutis::internal::events::Dispatch::new(
                name,
                rutis::events::Mode::Emit,
                rutis::internal::events::Payload::new(Arc::new(RawEvent(bytes.to_vec()))),
            );
            let res = rt.tokio.block_on(async {
                let res = rt.ctx.events().dispatch(&rt.ctx, d).await;
                drain_reentrant_work(rt).await;
                res
            });
            match res {
                Ok(_) => RUTIS_OK,
                Err(e) => {
                    set_last_error(e.to_string());
                    RUTIS_ERR_RUNTIME
                }
            }
        }
    })
}

/// Synchronously dispatch a `bail` event and return any result in `out_result`.
///
/// # Safety
/// `rt` must be live; `name`/`payload` readable for their lengths; `out_result`
/// null or writable.
#[no_mangle]
pub unsafe extern "C" fn rutis_bail_raw(
    rt: *mut RutisRuntime,
    name: *const u8,
    name_len: usize,
    payload: *const u8,
    payload_len: usize,
    out_result: *mut RutisBuf,
) -> i32 {
    catch_ffi_status(|| {
        let guard = match unsafe { CallGuard::enter(rt) } {
            Ok(g) => g,
            Err(code) => return code,
        };
        let rt = guard.rt();
        let name = match unsafe { read_utf8(name, name_len) } {
            Ok(s) => s,
            Err(code) => return code,
        };
        let bytes = match unsafe { read_bytes(payload, payload_len) } {
            Ok(b) => b,
            Err(code) => return code,
        };
        let res = {
            let _enter = rt.tokio.enter();
            rt.ctx.named(name).bail(RawEvent(bytes.to_vec()))
        };
        drain_if_outermost(rt);
        match res {
            Ok(Some(RawValue(res))) => {
                if !out_result.is_null() {
                    unsafe { *out_result = RutisBuf::from_vec(res) };
                }
                RUTIS_OK
            }
            Ok(None) => {
                if !out_result.is_null() {
                    unsafe { *out_result = RutisBuf::EMPTY };
                }
                RUTIS_NO_RESULT
            }
            Err(e) => {
                set_last_error(e.to_string());
                RUTIS_ERR_RUNTIME
            }
        }
    })
}

/// Synchronously dispatch a `bail` event into a caller-owned buffer.
///
/// # Safety
/// `rt` must be live; `name`/`payload` readable for their lengths; `out_ptr`
/// writable for `out_cap` bytes and `out_len` null or writable.
#[no_mangle]
pub unsafe extern "C" fn rutis_bail_raw_into(
    rt: *mut RutisRuntime,
    name: *const u8,
    name_len: usize,
    payload: *const u8,
    payload_len: usize,
    out_ptr: *mut u8,
    out_cap: usize,
    out_len: *mut usize,
) -> i32 {
    catch_ffi_status(|| {
        let guard = match unsafe { CallGuard::enter(rt) } {
            Ok(g) => g,
            Err(code) => return code,
        };
        let rt = guard.rt();
        let name = match unsafe { read_utf8(name, name_len) } {
            Ok(s) => s,
            Err(code) => return code,
        };
        let bytes = match unsafe { read_bytes(payload, payload_len) } {
            Ok(b) => b,
            Err(code) => return code,
        };
        let res = {
            let _enter = rt.tokio.enter();
            rt.ctx.named(name).bail(RawEvent(bytes.to_vec()))
        };
        drain_if_outermost(rt);
        match res {
            Ok(Some(RawValue(res))) => {
                if !out_len.is_null() {
                    unsafe { *out_len = res.len() };
                }
                if res.len() > out_cap {
                    return RUTIS_ERR_BUFFER_TOO_SMALL;
                }
                if !res.is_empty() {
                    if out_ptr.is_null() {
                        return RUTIS_ERR_NULL;
                    }
                    unsafe { ptr::copy_nonoverlapping(res.as_ptr(), out_ptr, res.len()) };
                }
                RUTIS_OK
            }
            Ok(None) => {
                if !out_len.is_null() {
                    unsafe { *out_len = 0 };
                }
                RUTIS_NO_RESULT
            }
            Err(e) => {
                set_last_error(e.to_string());
                RUTIS_ERR_RUNTIME
            }
        }
    })
}

/// Dispatch a `serial` event through `rt`'s [`rutis::EventBus`].
///
/// Safe to call reentrantly from inside a synchronous FFI listener callback:
/// synchronous listeners complete inline without nesting `block_on`; if an
/// async listener suspends during a reentrant call, returns
/// [`crate::RUTIS_ERR_REENTRANT`].
///
/// # Safety
/// `rt` must be live; `name`/`payload` readable for their lengths; `out_result`
/// null or writable.
#[no_mangle]
pub unsafe extern "C" fn rutis_serial_raw(
    rt: *mut RutisRuntime,
    name: *const u8,
    name_len: usize,
    payload: *const u8,
    payload_len: usize,
    out_result: *mut RutisBuf,
) -> i32 {
    catch_ffi_status(|| {
        let guard = match unsafe { CallGuard::enter(rt) } {
            Ok(g) => g,
            Err(code) => return code,
        };
        let rt = guard.rt();
        let name = match unsafe { read_utf8(name, name_len) } {
            Ok(s) => s,
            Err(code) => return code,
        };
        let bytes = match unsafe { read_bytes(payload, payload_len) } {
            Ok(b) => b,
            Err(code) => return code,
        };
        let res = match run_future(rt, rt.ctx.named(name).serial(RawEvent(bytes.to_vec()))) {
            Ok(r) => r,
            Err(code) => return code,
        };
        match res {
            Ok(Some(RawValue(res))) => {
                if !out_result.is_null() {
                    unsafe { *out_result = RutisBuf::from_vec(res) };
                }
                RUTIS_OK
            }
            Ok(None) => {
                if !out_result.is_null() {
                    unsafe { *out_result = RutisBuf::EMPTY };
                }
                RUTIS_NO_RESULT
            }
            Err(e) => {
                set_last_error(e.to_string());
                RUTIS_ERR_RUNTIME
            }
        }
    })
}

/// Dispatch a `parallel` event through `rt`'s [`rutis::EventBus`].
///
/// Safe to call reentrantly from inside a synchronous FFI listener callback:
/// synchronous listeners complete inline without nesting `block_on`; if an
/// async listener suspends during a reentrant call, returns
/// [`crate::RUTIS_ERR_REENTRANT`].
///
/// # Safety
/// `rt` must be live; `name`/`payload` readable for their given lengths.
#[no_mangle]
pub unsafe extern "C" fn rutis_parallel_raw(
    rt: *mut RutisRuntime,
    name: *const u8,
    name_len: usize,
    payload: *const u8,
    payload_len: usize,
) -> i32 {
    catch_ffi_status(|| {
        let guard = match unsafe { CallGuard::enter(rt) } {
            Ok(g) => g,
            Err(code) => return code,
        };
        let rt = guard.rt();
        let name = match unsafe { read_utf8(name, name_len) } {
            Ok(s) => s,
            Err(code) => return code,
        };
        let bytes = match unsafe { read_bytes(payload, payload_len) } {
            Ok(b) => b,
            Err(code) => return code,
        };
        let res = match run_future(rt, rt.ctx.named(name).parallel(RawEvent(bytes.to_vec()))) {
            Ok(r) => r,
            Err(code) => return code,
        };
        match res {
            Ok(()) => RUTIS_OK,
            Err(e) => {
                set_last_error(e.to_string());
                RUTIS_ERR_RUNTIME
            }
        }
    })
}
