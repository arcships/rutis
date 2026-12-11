//! In-process EventBus C-ABI functions routed directly through `rutis::EventBus`.

use std::ffi::c_void;
use std::ptr;
use std::sync::atomic::Ordering;
use std::sync::Arc;

use rutis::events::SyncCall;
use rutis::internal::CtxInternal;
use rutis::Event;
use serde::{Deserialize, Serialize};

use crate::{
    clear_last_error, read_bytes, read_utf8, rutis_buf_free, set_last_error, RutisBuf,
    RutisRuntime, SendPtr, RUTIS_ERR_BUFFER_TOO_SMALL, RUTIS_ERR_INVALID, RUTIS_ERR_NULL,
    RUTIS_ERR_RUNTIME, RUTIS_NO_RESULT, RUTIS_OK,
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
    clear_last_error();
    let Some(rt) = (unsafe { rt.as_ref() }) else {
        set_last_error("null RutisRuntime");
        return 0;
    };
    let Some(cb) = cb else {
        set_last_error("null callback");
        return 0;
    };
    let Ok(name) = (unsafe { read_utf8(name, name_len) }) else {
        return 0;
    };
    let ud = SendPtr(user_data);
    let _enter = rt.tokio.enter();
    let disposer = rt.ctx.listen::<RawEvent>().name(name).on_sync(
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
    );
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
}

/// Unregister a listener returned by [`rutis_on_sync`].
///
/// # Safety
/// `rt` must be a live [`RutisRuntime`].
#[no_mangle]
pub unsafe extern "C" fn rutis_off(rt: *mut RutisRuntime, listener_id: u64) -> i32 {
    clear_last_error();
    let Some(rt) = (unsafe { rt.as_ref() }) else {
        set_last_error("null RutisRuntime");
        return RUTIS_ERR_NULL;
    };
    let Some(disposer) = rt.listeners.lock().unwrap().remove(&listener_id) else {
        set_last_error(format!("unknown listener id {listener_id}"));
        return RUTIS_ERR_INVALID;
    };
    match rt.tokio.block_on(disposer.dispose()) {
        Ok(()) => RUTIS_OK,
        Err(e) => {
            set_last_error(e.to_string());
            RUTIS_ERR_RUNTIME
        }
    }
}

/// Emit a raw binary event through `rt`'s [`rutis::EventBus`].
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
    let Some(rt) = (unsafe { rt.as_ref() }) else {
        set_last_error("null RutisRuntime");
        return RUTIS_ERR_NULL;
    };
    let name = match unsafe { read_utf8(name, name_len) } {
        Ok(s) => s,
        Err(code) => return code,
    };
    let bytes = match unsafe { read_bytes(payload, payload_len) } {
        Ok(b) => b,
        Err(code) => return code,
    };
    let d = rutis::internal::events::Dispatch::new(
        name,
        rutis::events::Mode::Emit,
        rutis::internal::events::Payload::new(Arc::new(RawEvent(bytes.to_vec()))),
    );
    match rt.tokio.block_on(rt.ctx.events().dispatch(&rt.ctx, d)) {
        Ok(_) => RUTIS_OK,
        Err(e) => {
            set_last_error(e.to_string());
            RUTIS_ERR_RUNTIME
        }
    }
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
    let Some(rt) = (unsafe { rt.as_ref() }) else {
        set_last_error("null RutisRuntime");
        return RUTIS_ERR_NULL;
    };
    let name = match unsafe { read_utf8(name, name_len) } {
        Ok(s) => s,
        Err(code) => return code,
    };
    let bytes = match unsafe { read_bytes(payload, payload_len) } {
        Ok(b) => b,
        Err(code) => return code,
    };
    let _enter = rt.tokio.enter();
    match rt.ctx.named(name).bail(RawEvent(bytes.to_vec())) {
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
    let Some(rt) = (unsafe { rt.as_ref() }) else {
        set_last_error("null RutisRuntime");
        return RUTIS_ERR_NULL;
    };
    let name = match unsafe { read_utf8(name, name_len) } {
        Ok(s) => s,
        Err(code) => return code,
    };
    let bytes = match unsafe { read_bytes(payload, payload_len) } {
        Ok(b) => b,
        Err(code) => return code,
    };
    let _enter = rt.tokio.enter();
    match rt.ctx.named(name).bail(RawEvent(bytes.to_vec())) {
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
}

/// Dispatch a `serial` event through `rt`'s [`rutis::EventBus`].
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
    let Some(rt) = (unsafe { rt.as_ref() }) else {
        set_last_error("null RutisRuntime");
        return RUTIS_ERR_NULL;
    };
    let name = match unsafe { read_utf8(name, name_len) } {
        Ok(s) => s,
        Err(code) => return code,
    };
    let bytes = match unsafe { read_bytes(payload, payload_len) } {
        Ok(b) => b,
        Err(code) => return code,
    };
    match rt
        .tokio
        .block_on(rt.ctx.named(name).serial(RawEvent(bytes.to_vec())))
    {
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
}

/// Dispatch a `parallel` event through `rt`'s [`rutis::EventBus`].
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
    let Some(rt) = (unsafe { rt.as_ref() }) else {
        set_last_error("null RutisRuntime");
        return RUTIS_ERR_NULL;
    };
    let name = match unsafe { read_utf8(name, name_len) } {
        Ok(s) => s,
        Err(code) => return code,
    };
    let bytes = match unsafe { read_bytes(payload, payload_len) } {
        Ok(b) => b,
        Err(code) => return code,
    };
    match rt
        .tokio
        .block_on(rt.ctx.named(name).parallel(RawEvent(bytes.to_vec())))
    {
        Ok(()) => RUTIS_OK,
        Err(e) => {
            set_last_error(e.to_string());
            RUTIS_ERR_RUNTIME
        }
    }
}
