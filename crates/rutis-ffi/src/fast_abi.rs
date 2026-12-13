//! In-process `Host` `EventBus` and `HostDispatch` binary fast-path C ABI.

use std::ffi::{c_char, c_void};
use std::sync::Arc;

use rutis_ops::envelope::OpsError;
use rutis_ops::handle::{HandleId, Owner};

use crate::types::{
    catch_ffi, clear_err, copy_to_caller_buf, finish_status, read_byte_slice, read_c_str_opt,
    read_c_str_req, write_err, RutisBytes, RutisError,
};
use crate::{dispatcher, rutis_bytes_free};

pub const RUTIS_FAST_OK: i32 = 0;
pub const RUTIS_FAST_NO_RESULT: i32 = 1;

pub type RutisFastEventCb = extern "C" fn(
    payload: *const u8,
    payload_len: usize,
    userdata: *mut c_void,
    out_result: *mut RutisBytes,
) -> i32;

pub type RutisFastServiceCb = extern "C" fn(
    method: *const c_char,
    method_len: usize,
    payload: *const u8,
    payload_len: usize,
    userdata: *mut c_void,
    out_result: *mut RutisBytes,
) -> i32;

/// Register a fast synchronous event listener directly on `host`'s `EventBus`.
/// Returns `listener_id >= 1`, or `0` on error.
///
/// # Safety
/// `event` must be a NUL-terminated UTF-8 string; `userdata` must remain valid
/// while the listener is registered.
#[no_mangle]
pub unsafe extern "C" fn rutis_fast_on_sync(
    host: u64,
    event: *const c_char,
    cb: Option<RutisFastEventCb>,
    userdata: *mut c_void,
    out_err: *mut *mut RutisError,
) -> u64 {
    unsafe { clear_err(out_err) };
    let ud_addr = userdata as usize;
    let res = catch_ffi(move || {
        let Some(cb) = cb else {
            return Err(OpsError::invalid_params("null callback pointer"));
        };
        let ev = unsafe { read_c_str_req(event, "event") }?;
        let managed = dispatcher()
            .registry()
            .get_host(Owner::DEFAULT, HandleId(host))?;
        managed.on_sync_fast(
            ev,
            Arc::new(move |payload: &[u8]| {
                let mut out = RutisBytes::EMPTY;
                let rc = cb(
                    payload.as_ptr(),
                    payload.len(),
                    ud_addr as *mut c_void,
                    &mut out,
                );
                match rc {
                    RUTIS_FAST_OK => Ok(Some(unsafe { out.into_vec() })),
                    RUTIS_FAST_NO_RESULT => {
                        unsafe { rutis_bytes_free(out) };
                        Ok(None)
                    }
                    code => {
                        unsafe { rutis_bytes_free(out) };
                        Err(format!("fast event listener failed with status {code}"))
                    }
                }
            }),
        )
    });
    match res {
        Ok(id) => id,
        Err(err) => {
            unsafe { write_err(out_err, err) };
            0
        }
    }
}

/// Unregister a listener returned by [`rutis_fast_on_sync`] (reentrant-safe).
///
/// # Safety
/// `out_err` may be null or writable.
#[no_mangle]
pub unsafe extern "C" fn rutis_fast_off(
    host: u64,
    listener_id: u64,
    out_err: *mut *mut RutisError,
) -> i32 {
    unsafe { clear_err(out_err) };
    let res = catch_ffi(|| {
        let managed = dispatcher()
            .registry()
            .get_host(Owner::DEFAULT, HandleId(host))?;
        let removed = managed.off_fast(listener_id)?;
        if !removed {
            return Err(OpsError::invalid_params(format!(
                "unknown listener id {listener_id}"
            )));
        }
        Ok(0)
    });
    finish_status(res, out_err)
}

/// Synchronously dispatch a `bail` event on `host`'s `EventBus` and copy any
/// result directly into `out_buf[..out_cap]`.
///
/// # Safety
/// `event` must be NUL-terminated UTF-8; `payload` readable for `payload_len`;
/// `out_buf` writable for `out_cap`; `out_len` writable.
#[no_mangle]
pub unsafe extern "C" fn rutis_fast_bail_into(
    host: u64,
    event: *const c_char,
    payload: *const u8,
    payload_len: usize,
    out_buf: *mut u8,
    out_cap: usize,
    out_len: *mut usize,
    out_err: *mut *mut RutisError,
) -> i32 {
    unsafe { clear_err(out_err) };
    let res = catch_ffi(|| {
        let ev = unsafe { read_c_str_req(event, "event") }?;
        let bytes = unsafe { read_byte_slice(payload, payload_len, "payload") }?;
        let managed = dispatcher()
            .registry()
            .get_host(Owner::DEFAULT, HandleId(host))?;
        match managed.bail_fast(ev, bytes)? {
            None => {
                if !out_len.is_null() {
                    unsafe { *out_len = 0 };
                }
                Ok(1)
            }
            Some(val) => copy_to_caller_buf(&val, out_buf, out_cap, out_len),
        }
    });
    finish_status(res, out_err)
}

/// Enqueue a raw `emit` event on `host`'s `EventBus` (reentrant-safe).
///
/// # Safety
/// `event` must be NUL-terminated UTF-8; `payload` readable for `payload_len`.
#[no_mangle]
pub unsafe extern "C" fn rutis_fast_emit(
    host: u64,
    event: *const c_char,
    payload: *const u8,
    payload_len: usize,
    out_err: *mut *mut RutisError,
) -> i32 {
    unsafe { clear_err(out_err) };
    let res = catch_ffi(|| {
        let ev = unsafe { read_c_str_req(event, "event") }?;
        let bytes = unsafe { read_byte_slice(payload, payload_len, "payload") }?;
        let managed = dispatcher()
            .registry()
            .get_host(Owner::DEFAULT, HandleId(host))?;
        managed.emit_fast(ev, bytes)?;
        Ok(0)
    });
    finish_status(res, out_err)
}

/// Register a native binary service directly into `host`'s kernel `Ctx` under
/// `host_key(service)`.
///
/// # Safety
/// `service` must be NUL-terminated UTF-8; `userdata` valid while registered.
#[no_mangle]
pub unsafe extern "C" fn rutis_fast_service_register(
    host: u64,
    service: *const c_char,
    cb: Option<RutisFastServiceCb>,
    userdata: *mut c_void,
    out_err: *mut *mut RutisError,
) -> i32 {
    unsafe {
        rutis_fast_service_register_methods(host, service, std::ptr::null(), cb, userdata, out_err)
    }
}

/// Register a native binary service into `host`'s kernel `Ctx` under
/// `host_key(service)` with an explicit JSON array of exported method names
/// (e.g. `["now","get"]`), making the service callable by cross-language
/// runtime plugins (`bun:`, `py:`, `node:`, `go:`, `swift:`) and remote peers.
///
/// # Safety
/// `service` and optional `methods_json` must be NUL-terminated UTF-8;
/// `userdata` must remain valid while registered.
#[no_mangle]
pub unsafe extern "C" fn rutis_fast_service_register_methods(
    host: u64,
    service: *const c_char,
    methods_json: *const c_char,
    cb: Option<RutisFastServiceCb>,
    userdata: *mut c_void,
    out_err: *mut *mut RutisError,
) -> i32 {
    unsafe { clear_err(out_err) };
    let ud_addr = userdata as usize;
    let res = catch_ffi(move || {
        let Some(cb) = cb else {
            return Err(OpsError::invalid_params("null service callback pointer"));
        };
        let svc = unsafe { read_c_str_req(service, "service") }?;
        let methods_str = unsafe { read_c_str_opt(methods_json, "") }?;
        let methods: Option<Vec<String>> = if methods_str.trim().is_empty() {
            None
        } else {
            let parsed: Vec<String> = serde_json::from_str(methods_str).map_err(|e| {
                OpsError::invalid_params(format!("invalid methods_json array: {e}"))
            })?;
            Some(parsed)
        };
        let managed = dispatcher()
            .registry()
            .get_host(Owner::DEFAULT, HandleId(host))?;
        managed.register_fast_service(
            svc,
            methods,
            Arc::new(move |method: &str, payload: &[u8]| {
                let mut out = RutisBytes::EMPTY;
                let rc = cb(
                    method.as_ptr().cast::<c_char>(),
                    method.len(),
                    payload.as_ptr(),
                    payload.len(),
                    ud_addr as *mut c_void,
                    &mut out,
                );
                if rc == RUTIS_FAST_OK {
                    Ok(unsafe { out.into_vec() })
                } else {
                    unsafe { rutis_bytes_free(out) };
                    Err(format!("fast service returned error status {rc}"))
                }
            }),
        )?;
        Ok(0)
    });
    finish_status(res, out_err)
}

/// Withdraw a fast native service from `host`'s kernel `Ctx`.
///
/// # Safety
/// `service` must be NUL-terminated UTF-8.
#[no_mangle]
pub unsafe extern "C" fn rutis_fast_service_unregister(
    host: u64,
    service: *const c_char,
    out_err: *mut *mut RutisError,
) -> i32 {
    unsafe { clear_err(out_err) };
    let res = catch_ffi(|| {
        let svc = unsafe { read_c_str_req(service, "service") }?;
        let managed = dispatcher()
            .registry()
            .get_host(Owner::DEFAULT, HandleId(host))?;
        let _ = managed.unregister_fast_service(svc)?;
        Ok(0)
    });
    finish_status(res, out_err)
}

/// Invoke `service.method` on `host` and copy the response into `out_buf[..out_cap]`.
///
/// # Safety
/// `service` and `method` must be NUL-terminated UTF-8; `payload` readable for
/// `payload_len`; `out_buf` writable for `out_cap`; `out_len` writable.
#[no_mangle]
pub unsafe extern "C" fn rutis_fast_service_call_into(
    host: u64,
    service: *const c_char,
    method: *const c_char,
    payload: *const u8,
    payload_len: usize,
    out_buf: *mut u8,
    out_cap: usize,
    out_len: *mut usize,
    out_err: *mut *mut RutisError,
) -> i32 {
    unsafe { clear_err(out_err) };
    let res = catch_ffi(|| {
        let svc = unsafe { read_c_str_req(service, "service") }?;
        let mth = unsafe { read_c_str_req(method, "method") }?;
        let bytes = unsafe { read_byte_slice(payload, payload_len, "payload") }?;
        let managed = dispatcher()
            .registry()
            .get_host(Owner::DEFAULT, HandleId(host))?;
        let val = managed.call_fast_service(svc, mth, bytes)?;
        copy_to_caller_buf(&val, out_buf, out_cap, out_len)
    });
    finish_status(res, out_err)
}
