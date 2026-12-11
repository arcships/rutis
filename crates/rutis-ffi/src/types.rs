//! Core `#[repr(C)]` buffer, error, and FFI boundary conversion helpers for
//! `rutis-ffi`.

use std::borrow::Cow;
use std::ffi::{c_char, CStr, CString};
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::ptr;
use std::slice;

use rutis_ops::envelope::{codes, OpsError};
use rutis_ops::handle::HandleId;

/// Owned byte buffer exchanged across the C ABI.
#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct RutisBytes {
    pub ptr: *mut u8,
    pub len: usize,
    pub cap: usize,
}

impl RutisBytes {
    pub const EMPTY: Self = Self {
        ptr: ptr::null_mut(),
        len: 0,
        cap: 0,
    };

    pub(crate) fn from_vec(mut vec: Vec<u8>) -> Self {
        if vec.is_empty() && vec.capacity() == 0 {
            return Self::EMPTY;
        }
        let out = Self {
            ptr: vec.as_mut_ptr(),
            len: vec.len(),
            cap: vec.capacity(),
        };
        std::mem::forget(vec);
        out
    }

    pub(crate) unsafe fn into_vec(self) -> Vec<u8> {
        if self.ptr.is_null() {
            Vec::new()
        } else {
            unsafe { Vec::from_raw_parts(self.ptr, self.len, self.cap) }
        }
    }
}

/// Opaque per-call structured error handle returned via `RutisError **out_err`.
pub struct RutisError {
    pub(crate) code: u32,
    pub(crate) message: CString,
    pub(crate) json: CString,
}

impl RutisError {
    pub(crate) fn from_ops(err: OpsError) -> *mut Self {
        let code = err.0.code;
        let message = sanitize_cstring(&err.0.message);
        let json_str = serde_json::to_string(&err.0).unwrap_or_else(|_| {
            format!(
                r#"{{"code":{code},"kind":"internal_error","message":"failed to serialize error","retryable":false}}"#
            )
        });
        let json = sanitize_cstring(&json_str);
        Box::into_raw(Box::new(Self {
            code,
            message,
            json,
        }))
    }
}

pub(crate) fn sanitize_cstring(s: &str) -> CString {
    match CString::new(s) {
        Ok(c) => c,
        Err(_) => CString::new(s.replace('\0', "\u{FFFD}")).expect("NUL replaced"),
    }
}

pub(crate) unsafe fn read_c_str_req<'a>(
    ptr: *const c_char,
    field: &str,
) -> Result<&'a str, OpsError> {
    if ptr.is_null() {
        return Err(OpsError::invalid_params(format!("null {field} pointer")));
    }
    unsafe { CStr::from_ptr(ptr) }
        .to_str()
        .map_err(|e| OpsError::invalid_params(format!("invalid UTF-8 in {field}: {e}")))
}

pub(crate) unsafe fn read_c_str_opt(ptr: *const c_char, default: &str) -> Result<&str, OpsError> {
    if ptr.is_null() {
        return Ok(default);
    }
    unsafe { CStr::from_ptr(ptr) }
        .to_str()
        .map_err(|e| OpsError::invalid_params(format!("invalid UTF-8 in params_json: {e}")))
}

pub(crate) unsafe fn read_byte_slice<'a>(
    ptr: *const u8,
    len: usize,
    name: &str,
) -> Result<&'a [u8], OpsError> {
    if len == 0 {
        return Ok(&[]);
    }
    if ptr.is_null() {
        return Err(OpsError::invalid_params(format!(
            "null {name} pointer with non-zero length {len}"
        )));
    }
    Ok(unsafe { slice::from_raw_parts(ptr, len) })
}

pub(crate) fn copy_to_caller_buf(
    val: &[u8],
    out_buf: *mut u8,
    out_cap: usize,
    out_len: *mut usize,
) -> Result<i32, OpsError> {
    if out_len.is_null() {
        return Err(OpsError::invalid_params("null out_len pointer"));
    }
    unsafe { *out_len = val.len() };
    if val.len() > out_cap {
        return Err(OpsError::buffer_too_small(val.len(), out_cap));
    }
    if !val.is_empty() {
        if out_buf.is_null() {
            return Err(OpsError::invalid_params("null out_buf pointer"));
        }
        unsafe { ptr::copy_nonoverlapping(val.as_ptr(), out_buf, val.len()) };
    }
    Ok(0)
}

pub(crate) unsafe fn clear_err(out_err: *mut *mut RutisError) {
    if !out_err.is_null() {
        unsafe { *out_err = ptr::null_mut() };
    }
}

pub(crate) unsafe fn write_err(out_err: *mut *mut RutisError, err: OpsError) {
    if !out_err.is_null() {
        unsafe { *out_err = RutisError::from_ops(err) };
    }
}

pub(crate) fn finish_status(res: Result<i32, OpsError>, out_err: *mut *mut RutisError) -> i32 {
    match res {
        Ok(code) => code,
        Err(err) => {
            unsafe { write_err(out_err, err) };
            -1
        }
    }
}

pub(crate) fn catch_ffi<T>(f: impl FnOnce() -> Result<T, OpsError>) -> Result<T, OpsError> {
    match catch_unwind(AssertUnwindSafe(f)) {
        Ok(res) => res,
        Err(payload) => {
            let msg = payload
                .downcast_ref::<&str>()
                .map(|s| (*s).to_owned())
                .or_else(|| payload.downcast_ref::<String>().cloned())
                .unwrap_or_else(|| "panic across FFI boundary".into());
            Err(OpsError::new(
                codes::INTERNAL_PANIC,
                "internal_panic",
                msg,
                false,
                None,
            ))
        }
    }
}

pub(crate) fn extract_inline_abort(
    params_json: &str,
) -> Result<(Cow<'_, str>, Option<HandleId>), OpsError> {
    if !params_json.contains("\"__abort\"") {
        return Ok((Cow::Borrowed(params_json), None));
    }
    let mut map: serde_json::Map<String, serde_json::Value> =
        serde_json::from_str(params_json).map_err(|e| OpsError::invalid_params(e.to_string()))?;
    let abort = match map.remove("__abort") {
        Some(val) => Some(
            serde_json::from_value::<HandleId>(val)
                .map_err(|e| OpsError::invalid_params(format!("invalid __abort handle: {e}")))?,
        ),
        None => None,
    };
    let rest = serde_json::to_string(&map).map_err(|e| OpsError::invalid_params(e.to_string()))?;
    Ok((Cow::Owned(rest), abort))
}
