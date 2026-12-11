//! Additive in-process C-ABI and cross-process shared-memory FFI for `rutis`.
//!
//! Exposes a stable `#[repr(C)]` interface (`include/rutis_ffi.h`) usable from
//! C, Python (`ctypes`/`cffi`), Bun (`bun:ffi`), Node, Go (`cgo`), and Swift.
//! All event dispatches route through `rutis::EventBus` without bypassing host
//! listener ordering, disposal, or dispatch modes.

use std::cell::RefCell;
use std::collections::HashMap;
use std::ffi::{c_char, c_void, CString};
use std::ptr;
use std::slice;
use std::sync::atomic::AtomicU64;
use std::sync::{Arc, Mutex, RwLock};

use rutis::host::CtxHost;
use rutis::{Ctx, Disposer};

mod events_ffi;
mod services_ffi;
#[cfg(unix)]
mod shm_ffi;

pub use events_ffi::{
    rutis_bail_raw, rutis_bail_raw_into, rutis_emit_raw, rutis_off, rutis_on_sync,
    rutis_parallel_raw, rutis_serial_raw, RutisEventCb,
};
pub use services_ffi::{
    rutis_service_call_raw, rutis_service_register_raw, rutis_service_unregister, RutisServiceCb,
};
#[cfg(unix)]
pub use shm_ffi::{
    rutis_shm_attach, rutis_shm_close, rutis_shm_free, rutis_shm_pair, rutis_shm_recv,
    rutis_shm_send, RutisShmChannel,
};

pub const RUTIS_OK: i32 = 0;
pub const RUTIS_NO_RESULT: i32 = 1;
pub const RUTIS_ERR_NULL: i32 = -1;
pub const RUTIS_ERR_UTF8: i32 = -2;
pub const RUTIS_ERR_RUNTIME: i32 = -3;
pub const RUTIS_ERR_CLOSED: i32 = -4;
pub const RUTIS_ERR_INVALID: i32 = -5;
pub const RUTIS_ERR_BUFFER_TOO_SMALL: i32 = -6;

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct RutisBuf {
    pub ptr: *mut u8,
    pub len: usize,
    pub cap: usize,
}

impl RutisBuf {
    pub const EMPTY: Self = Self {
        ptr: ptr::null_mut(),
        len: 0,
        cap: 0,
    };

    pub(crate) fn from_vec(mut vec: Vec<u8>) -> Self {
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

pub(crate) struct SendPtr(pub(crate) *mut c_void);
impl SendPtr {
    #[inline]
    pub(crate) fn as_ptr(&self) -> *mut c_void {
        self.0
    }
}
// SAFETY: foreign caller guarantees `user_data` validity across callback lifetime.
unsafe impl Send for SendPtr {}
unsafe impl Sync for SendPtr {}

pub(crate) struct ServiceEntry {
    pub(crate) cb: RutisServiceCb,
    pub(crate) user_data: SendPtr,
}

pub struct RutisRuntime {
    pub(crate) tokio: tokio::runtime::Runtime,
    pub(crate) ctx: Ctx,
    pub(crate) next_id: AtomicU64,
    pub(crate) listeners: Mutex<HashMap<u64, Disposer>>,
    pub(crate) services: RwLock<HashMap<String, Arc<ServiceEntry>>>,
}

thread_local! {
    static LAST_ERROR: RefCell<Option<CString>> = const { RefCell::new(None) };
}

pub(crate) fn set_last_error(msg: impl Into<String>) {
    let text = msg.into().replace('\0', " ");
    LAST_ERROR.with(|slot| {
        *slot.borrow_mut() = CString::new(text).ok();
    });
}

pub(crate) fn clear_last_error() {
    LAST_ERROR.with(|slot| {
        *slot.borrow_mut() = None;
    });
}

pub(crate) unsafe fn read_utf8<'a>(ptr: *const u8, len: usize) -> Result<&'a str, i32> {
    if ptr.is_null() {
        set_last_error("null string pointer");
        return Err(RUTIS_ERR_NULL);
    }
    let bytes = unsafe { slice::from_raw_parts(ptr, len) };
    std::str::from_utf8(bytes).map_err(|e| {
        set_last_error(format!("invalid UTF-8: {e}"));
        RUTIS_ERR_UTF8
    })
}

pub(crate) unsafe fn read_bytes<'a>(ptr: *const u8, len: usize) -> Result<&'a [u8], i32> {
    if len == 0 {
        return Ok(&[]);
    }
    if ptr.is_null() {
        set_last_error("null payload pointer with non-zero length");
        return Err(RUTIS_ERR_NULL);
    }
    Ok(unsafe { slice::from_raw_parts(ptr, len) })
}

#[no_mangle]
pub extern "C" fn rutis_buf_alloc(len: usize) -> RutisBuf {
    RutisBuf::from_vec(vec![0u8; len])
}

/// Free a buffer previously returned by `rutis-ffi`.
///
/// # Safety
/// `buf` must be empty or returned by `rutis_buf_alloc` / a `rutis-ffi` call
/// and must not be freed more than once.
#[no_mangle]
pub unsafe extern "C" fn rutis_buf_free(buf: RutisBuf) {
    if !buf.ptr.is_null() && buf.cap > 0 {
        drop(unsafe { buf.into_vec() });
    }
}

#[no_mangle]
pub extern "C" fn rutis_last_error() -> *const c_char {
    LAST_ERROR.with(|slot| match slot.borrow().as_ref() {
        Some(cstr) => cstr.as_ptr(),
        None => ptr::null(),
    })
}

#[no_mangle]
pub extern "C" fn rutis_runtime_new() -> *mut RutisRuntime {
    clear_last_error();
    let tokio = match tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
    {
        Ok(rt) => rt,
        Err(e) => {
            set_last_error(format!("failed to start tokio runtime: {e}"));
            return ptr::null_mut();
        }
    };
    let _enter = tokio.enter();
    let ctx = match Ctx::root() {
        Ok(ctx) => ctx,
        Err(e) => {
            set_last_error(format!("failed to create root Ctx: {e}"));
            return ptr::null_mut();
        }
    };
    Box::into_raw(Box::new(RutisRuntime {
        tokio,
        ctx,
        next_id: AtomicU64::new(1),
        listeners: Mutex::new(HashMap::new()),
        services: RwLock::new(HashMap::new()),
    }))
}

/// Dispose registered listeners and free a [`RutisRuntime`].
///
/// # Safety
/// `rt` must be null or a pointer returned by [`rutis_runtime_new`] that is
/// no longer used concurrently and has not already been freed.
#[no_mangle]
pub unsafe extern "C" fn rutis_runtime_free(rt: *mut RutisRuntime) {
    if rt.is_null() {
        return;
    }
    let rt = unsafe { Box::from_raw(rt) };
    let disposers: Vec<Disposer> = rt
        .listeners
        .lock()
        .unwrap()
        .drain()
        .map(|(_, d)| d)
        .collect();
    rt.tokio.block_on(async move {
        for d in disposers {
            let _ = d.dispose().await;
        }
    });
    drop(rt);
}
