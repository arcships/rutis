//! Direct in-process binary service registration and invocation C-ABI.

use std::ffi::c_void;
use std::sync::Arc;

use crate::{
    catch_ffi_status, clear_last_error, drain_if_outermost, read_bytes, read_utf8, rutis_buf_free,
    set_last_error, CallGuard, RutisBuf, RutisRuntime, SendPtr, ServiceEntry, RUTIS_ERR_INVALID,
    RUTIS_ERR_NULL, RUTIS_OK,
};

pub type RutisServiceCb = extern "C" fn(
    method: *const u8,
    method_len: usize,
    args: *const u8,
    args_len: usize,
    user_data: *mut c_void,
    out_result: *mut RutisBuf,
) -> i32;

/// Register an in-process binary service callback on `rt`.
///
/// # Safety
/// `rt` must be live, `name` valid UTF-8 for `name_len` bytes, and `user_data`
/// valid while the service remains registered.
#[no_mangle]
pub unsafe extern "C" fn rutis_service_register_raw(
    rt: *mut RutisRuntime,
    name: *const u8,
    name_len: usize,
    cb: Option<RutisServiceCb>,
    user_data: *mut c_void,
) -> i32 {
    catch_ffi_status(|| {
        clear_last_error();
        let guard = match unsafe { CallGuard::enter(rt) } {
            Ok(g) => g,
            Err(code) => return code,
        };
        let rt = guard.rt();
        let Some(cb) = cb else {
            set_last_error("null service callback");
            return RUTIS_ERR_NULL;
        };
        let name = match unsafe { read_utf8(name, name_len) } {
            Ok(s) => s,
            Err(code) => return code,
        };
        rt.services.write().unwrap().insert(
            name.to_owned(),
            Arc::new(ServiceEntry {
                cb,
                user_data: SendPtr(user_data),
            }),
        );
        RUTIS_OK
    })
}

/// Unregister a previously registered binary service on `rt`.
///
/// # Safety
/// `rt` must be live and `name` readable for `name_len` bytes.
#[no_mangle]
pub unsafe extern "C" fn rutis_service_unregister(
    rt: *mut RutisRuntime,
    name: *const u8,
    name_len: usize,
) -> i32 {
    catch_ffi_status(|| {
        clear_last_error();
        let guard = match unsafe { CallGuard::enter(rt) } {
            Ok(g) => g,
            Err(code) => return code,
        };
        let rt = guard.rt();
        let name = match unsafe { read_utf8(name, name_len) } {
            Ok(s) => s,
            Err(code) => return code,
        };
        if rt.services.write().unwrap().remove(name).is_some() {
            RUTIS_OK
        } else {
            set_last_error(format!("service {name} is not registered"));
            RUTIS_ERR_INVALID
        }
    })
}

/// Invoke a registered binary service directly in-process.
///
/// # Safety
/// `rt` must be live; `name`, `method`, and `args` readable for their lengths;
/// `out_result` null or writable.
#[no_mangle]
pub unsafe extern "C" fn rutis_service_call_raw(
    rt: *mut RutisRuntime,
    name: *const u8,
    name_len: usize,
    method: *const u8,
    method_len: usize,
    args: *const u8,
    args_len: usize,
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
        let method_str = match unsafe { read_utf8(method, method_len) } {
            Ok(s) => s,
            Err(code) => return code,
        };
        let args_bytes = match unsafe { read_bytes(args, args_len) } {
            Ok(b) => b,
            Err(code) => return code,
        };
        let entry = rt.services.read().unwrap().get(name).cloned();
        let Some(entry) = entry else {
            set_last_error(format!("service {name} is not registered"));
            return RUTIS_ERR_INVALID;
        };
        let mut out = RutisBuf::EMPTY;
        let status = (entry.cb)(
            method_str.as_ptr(),
            method_str.len(),
            args_bytes.as_ptr(),
            args_bytes.len(),
            entry.user_data.0,
            &mut out,
        );
        drain_if_outermost(rt);
        if !out_result.is_null() {
            unsafe { *out_result = out };
        } else if !out.ptr.is_null() {
            unsafe { rutis_buf_free(out) };
        }
        status
    })
}
