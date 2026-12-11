//! Additive in-process C-ABI and cross-process shared-memory FFI for `rutis`.
//!
//! Exposes a stable `#[repr(C)]` interface (`include/rutis_ffi.h`) usable from
//! C, Python (`ctypes`/`cffi`), Bun (`bun:ffi`), Node, Go (`cgo`), and Swift.
//! All event dispatches route through `rutis::EventBus` without bypassing host
//! listener ordering, disposal, or dispatch modes.
//!
//! # Threading, Ownership, and Reentrancy
//!
//! - **Callback thread**: `RutisRuntime` embeds a `current_thread` Tokio
//!   runtime. Every `RutisEventCb` and `RutisServiceCb` runs synchronously on
//!   the calling thread of the dispatch/call.
//! - **Buffer ownership**: Output buffers (`RutisBuf`) returned by
//!   `rutis_bail_raw`, `rutis_serial_raw`, `rutis_service_call_raw`, and
//!   `rutis_shm_recv` are Rust-allocated and must be freed once via
//!   `rutis_buf_free`. Buffers written to `*out_result` inside a callback must
//!   be allocated via `rutis_buf_alloc`; ownership transfers to `rutis-ffi` when
//!   the callback returns.
//! - **Reentrancy**: Callbacks may safely call `rutis_on_sync`, `rutis_off`,
//!   `rutis_bail_raw`, `rutis_bail_raw_into`, `rutis_serial_raw`,
//!   `rutis_parallel_raw`, `rutis_emit_raw`, `rutis_service_*`, and
//!   `rutis_runtime_free`:
//!   - `rutis_serial_raw` and `rutis_parallel_raw` poll inline without nesting
//!     `Runtime::block_on`; synchronous FFI listeners complete immediately, and
//!     any async listener that suspends returns [`RUTIS_ERR_REENTRANT`].
//!   - `rutis_emit_raw` validates and enqueues synchronously on the FIFO queue,
//!     draining before the outermost FFI call returns.
//!   - `rutis_off` withdraws the listener from the bus immediately and completes
//!     or queues cleanup for drain before the outermost FFI call returns.
//!   - `rutis_runtime_free` defers deallocation until the outermost active FFI
//!     call returns; subsequent calls on that runtime return [`RUTIS_ERR_CLOSED`].
//! - See `docs/guide/c-abi-and-shm.md` and `docs/guide/c-abi-and-shm.en.md` for
//!   full usage guides.

use std::cell::RefCell;
use std::collections::HashMap;
use std::ffi::{c_char, c_void, CString};
use std::future::Future;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::ptr;
use std::slice;
use std::sync::atomic::AtomicU64;
use std::sync::{Arc, Mutex, RwLock};
use std::task::{Context, Poll, Waker};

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
    rutis_shm_attach, rutis_shm_close, rutis_shm_create, rutis_shm_free, rutis_shm_pair,
    rutis_shm_recv, rutis_shm_send, RutisShmChannel,
};

pub const RUTIS_OK: i32 = 0;
pub const RUTIS_NO_RESULT: i32 = 1;
pub const RUTIS_ERR_NULL: i32 = -1;
pub const RUTIS_ERR_UTF8: i32 = -2;
pub const RUTIS_ERR_RUNTIME: i32 = -3;
pub const RUTIS_ERR_CLOSED: i32 = -4;
pub const RUTIS_ERR_INVALID: i32 = -5;
pub const RUTIS_ERR_BUFFER_TOO_SMALL: i32 = -6;
pub const RUTIS_ERR_REENTRANT: i32 = -7;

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

#[derive(Default)]
pub(crate) struct LifecycleState {
    pub(crate) active_calls: usize,
    pub(crate) deferred_free: bool,
}

pub struct RutisRuntime {
    pub(crate) tokio: tokio::runtime::Runtime,
    pub(crate) ctx: Ctx,
    pub(crate) next_id: AtomicU64,
    pub(crate) listeners: Mutex<HashMap<u64, Disposer>>,
    pub(crate) services: RwLock<HashMap<String, Arc<ServiceEntry>>>,
    pub(crate) lifecycle: Mutex<LifecycleState>,
    pub(crate) reentrant_tasks: Mutex<Vec<tokio::task::JoinHandle<()>>>,
}

pub(crate) struct CallGuard {
    rt: *mut RutisRuntime,
}

impl CallGuard {
    /// Enter an active FFI call on `rt`. Returns `RUTIS_ERR_NULL` for null or
    /// `RUTIS_ERR_CLOSED` if `rutis_runtime_free` has already been requested.
    pub(crate) unsafe fn enter(rt: *mut RutisRuntime) -> Result<Self, i32> {
        let Some(r) = (unsafe { rt.as_ref() }) else {
            set_last_error("null RutisRuntime");
            return Err(RUTIS_ERR_NULL);
        };
        let mut st = r.lifecycle.lock().unwrap();
        if st.deferred_free {
            set_last_error("RutisRuntime is closing");
            return Err(RUTIS_ERR_CLOSED);
        }
        st.active_calls += 1;
        drop(st);
        Ok(Self { rt })
    }

    #[inline]
    pub(crate) fn rt(&self) -> &RutisRuntime {
        // SAFETY: `active_calls >= 1` prevents `rutis_runtime_free` from
        // deallocating `self.rt` until `CallGuard::drop` runs.
        unsafe { &*self.rt }
    }
}

impl Drop for CallGuard {
    fn drop(&mut self) {
        let should_free = {
            let r = unsafe { &*self.rt };
            let mut st = r.lifecycle.lock().unwrap();
            st.active_calls -= 1;
            st.active_calls == 0 && st.deferred_free
        };
        if should_free {
            // SAFETY: last active call ended after `rutis_runtime_free`
            // transferred ownership to the deferred path.
            free_runtime_owned(unsafe { Box::from_raw(self.rt) });
        }
    }
}

pub(crate) fn in_tokio_context() -> bool {
    tokio::runtime::Handle::try_current().is_ok()
}

pub(crate) fn push_reentrant_task(rt: &RutisRuntime, handle: tokio::task::JoinHandle<()>) {
    rt.reentrant_tasks.lock().unwrap().push(handle);
}

pub(crate) async fn drain_reentrant_work(rt: &RutisRuntime) {
    loop {
        let handles: Vec<_> = {
            let mut guard = rt.reentrant_tasks.lock().unwrap();
            if guard.is_empty() {
                break;
            }
            std::mem::take(&mut *guard)
        };
        for handle in handles {
            let _ = handle.await;
        }
    }
}

pub(crate) fn drain_if_outermost(rt: &RutisRuntime) {
    if in_tokio_context() {
        return;
    }
    let has_work = !rt.reentrant_tasks.lock().unwrap().is_empty();
    if has_work {
        rt.tokio.block_on(drain_reentrant_work(rt));
    }
}

/// Drive `fut` to completion on `rt`.
/// - Outside any Tokio runtime context: runs `rt.tokio.block_on` and drains
///   any queued reentrant background work before returning.
/// - Inside a Tokio runtime context (reentrant callback): polls `fut` inline
///   without nesting `block_on`. Synchronous FFI listeners complete `Ready`
///   immediately; an async future that genuinely suspends returns
///   `Err(RUTIS_ERR_REENTRANT)` instead of panicking.
pub(crate) fn run_future<F, T>(rt: &RutisRuntime, fut: F) -> Result<T, i32>
where
    F: Future<Output = T>,
{
    if in_tokio_context() {
        let mut fut = std::pin::pin!(fut);
        let mut cx = Context::from_waker(Waker::noop());
        match fut.as_mut().poll(&mut cx) {
            Poll::Ready(out) => Ok(out),
            Poll::Pending => {
                set_last_error("async operation cannot block reentrantly from inside a callback");
                Err(RUTIS_ERR_REENTRANT)
            }
        }
    } else {
        let out = rt.tokio.block_on(async move {
            let out = fut.await;
            drain_reentrant_work(rt).await;
            out
        });
        Ok(out)
    }
}

pub(crate) fn catch_ffi_status(f: impl FnOnce() -> i32) -> i32 {
    match catch_unwind(AssertUnwindSafe(f)) {
        Ok(code) => code,
        Err(_) => {
            set_last_error("unexpected Rust panic across FFI boundary");
            RUTIS_ERR_RUNTIME
        }
    }
}

fn free_runtime_owned(rt: Box<RutisRuntime>) {
    let cleanup = move || {
        let disposers: Vec<Disposer> = rt
            .listeners
            .lock()
            .unwrap()
            .drain()
            .map(|(_, d)| d)
            .collect();
        rt.tokio.block_on(async {
            drain_reentrant_work(&rt).await;
            for d in disposers {
                let _ = d.dispose().await;
            }
            drain_reentrant_work(&rt).await;
        });
        drop(rt);
    };
    if in_tokio_context() {
        let _ = std::thread::spawn(cleanup).join();
    } else {
        cleanup();
    }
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
        lifecycle: Mutex::new(LifecycleState::default()),
        reentrant_tasks: Mutex::new(Vec::new()),
    }))
}

/// Dispose registered listeners and free a [`RutisRuntime`].
///
/// If called reentrantly from inside an active FFI listener or service
/// callback on `rt`, deallocation is deferred until the outermost FFI call on
/// `rt` returns; further reentrant calls on `rt` return [`RUTIS_ERR_CLOSED`].
///
/// # Safety
/// `rt` must be null or a pointer returned by [`rutis_runtime_new`] that is
/// not used concurrently from another thread and has not already been freed.
#[no_mangle]
pub unsafe extern "C" fn rutis_runtime_free(rt: *mut RutisRuntime) {
    let _ = catch_unwind(AssertUnwindSafe(|| {
        if rt.is_null() {
            return;
        }
        let defer = {
            let r = unsafe { &*rt };
            let mut st = r.lifecycle.lock().unwrap();
            if st.deferred_free {
                return;
            }
            st.deferred_free = true;
            st.active_calls > 0
        };
        if defer {
            set_last_error("rutis_runtime_free deferred until active callback returns");
            return;
        }
        free_runtime_owned(unsafe { Box::from_raw(rt) });
    }));
}
