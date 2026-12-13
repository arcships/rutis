//! Batched binary channel data-plane C ABI functions.

use std::slice;
use std::time::Duration;

use rutis_bridge::channel::RecvIntoOutcome;
use rutis_ops::channel::timeout_err;
use rutis_ops::envelope::OpsError;
use rutis_ops::handle::{HandleId, Owner};

use crate::dispatcher;
use crate::types::{catch_ffi, clear_err, finish_status, read_byte_slice, RutisBytes, RutisError};

fn decode_timeout(timeout_ms: u64) -> Option<Duration> {
    (timeout_ms != u64::MAX).then(|| Duration::from_millis(timeout_ms))
}

/// Send one binary frame over a `Channel` handle.
///
/// # Safety
/// `ptr` must be readable for `len` bytes.
#[no_mangle]
pub unsafe extern "C" fn rutis_channel_send(
    channel: u64,
    ptr: *const u8,
    len: usize,
    out_err: *mut *mut RutisError,
) -> i32 {
    unsafe { clear_err(out_err) };
    let res = catch_ffi(|| {
        let bytes = unsafe { read_byte_slice(ptr, len, "ptr") }?;
        let ch = dispatcher()
            .registry()
            .get_channel(Owner::DEFAULT, HandleId(channel))?;
        ch.send(bytes)?;
        Ok(0)
    });
    finish_status(res, out_err)
}

/// Send a packed batch of binary frames (`[u32_le len][bytes]...`) in one FFI
/// crossing. Writes the number of frames sent into `*out_count` when non-null.
///
/// # Safety
/// `packed_ptr` must be readable for `packed_len` bytes; `out_count` null or writable.
#[no_mangle]
pub unsafe extern "C" fn rutis_channel_send_batch(
    channel: u64,
    packed_ptr: *const u8,
    packed_len: usize,
    out_count: *mut usize,
    out_err: *mut *mut RutisError,
) -> i32 {
    unsafe { clear_err(out_err) };
    let res = catch_ffi(|| {
        let packed = unsafe { read_byte_slice(packed_ptr, packed_len, "packed_ptr") }?;
        let ch = dispatcher()
            .registry()
            .get_channel(Owner::DEFAULT, HandleId(channel))?;
        let count = ch.send_batch_packed(packed)?;
        if !out_count.is_null() {
            unsafe { *out_count = count };
        }
        Ok(0)
    });
    finish_status(res, out_err)
}

/// Receive one binary frame from `channel` (`0` = frame written to `*out_frame`,
/// `1` = clean EOF, `-1` = error/timeout in `*out_err`).
///
/// # Safety
/// `out_frame` must be a valid writable pointer.
#[no_mangle]
pub unsafe extern "C" fn rutis_channel_recv(
    channel: u64,
    timeout_ms: u64,
    out_frame: *mut RutisBytes,
    out_err: *mut *mut RutisError,
) -> i32 {
    unsafe { clear_err(out_err) };
    let res = catch_ffi(|| {
        if out_frame.is_null() {
            return Err(OpsError::invalid_params("null out_frame pointer"));
        }
        let ch = dispatcher()
            .registry()
            .get_channel(Owner::DEFAULT, HandleId(channel))?;
        match ch.recv(decode_timeout(timeout_ms))? {
            Some(bytes) => {
                unsafe { *out_frame = RutisBytes::from_vec(bytes) };
                Ok(0)
            }
            None => {
                unsafe { *out_frame = RutisBytes::EMPTY };
                Ok(1)
            }
        }
    });
    finish_status(res, out_err)
}

/// Zero-allocation receive directly into caller-provided `out_buf[..out_cap]`.
///
/// Returns `0` on frame (`*out_len = frame_len`), `1` on clean EOF, or `-1` on
/// error. When `out_cap` is smaller than the next frame, leaves the frame unread
/// in the channel, sets `*out_len = needed`, and returns `-1` with error code
/// `BUFFER_TOO_SMALL` (`3006`).
///
/// # Safety
/// `out_buf` must be writable for `out_cap` bytes; `out_len` must be writable.
#[no_mangle]
pub unsafe extern "C" fn rutis_channel_recv_into(
    channel: u64,
    timeout_ms: u64,
    out_buf: *mut u8,
    out_cap: usize,
    out_len: *mut usize,
    out_err: *mut *mut RutisError,
) -> i32 {
    unsafe { clear_err(out_err) };
    let res = catch_ffi(|| {
        if out_len.is_null() {
            return Err(OpsError::invalid_params("null out_len pointer"));
        }
        if out_cap > 0 && out_buf.is_null() {
            return Err(OpsError::invalid_params("null out_buf pointer"));
        }
        let dst = if out_cap == 0 {
            &mut [][..]
        } else {
            unsafe { slice::from_raw_parts_mut(out_buf, out_cap) }
        };
        let ch = dispatcher()
            .registry()
            .get_channel(Owner::DEFAULT, HandleId(channel))?;
        match ch.recv_into(dst, decode_timeout(timeout_ms))? {
            RecvIntoOutcome::Frame(n) => {
                unsafe { *out_len = n };
                Ok(0)
            }
            RecvIntoOutcome::Closed => {
                unsafe { *out_len = 0 };
                Ok(1)
            }
            RecvIntoOutcome::Timeout => Err(timeout_err()),
            RecvIntoOutcome::TooSmall { needed } => {
                unsafe { *out_len = needed };
                Err(OpsError::buffer_too_small(needed, out_cap))
            }
        }
    });
    finish_status(res, out_err)
}

/// Wait up to `timeout_ms` for at least one frame, then immediately drain ready
/// frames up to `max_frames` / `max_bytes` into `[u32_le len][bytes]...`.
///
/// # Safety
/// `out_packed` must be a valid writable pointer.
#[no_mangle]
pub unsafe extern "C" fn rutis_channel_recv_batch(
    channel: u64,
    timeout_ms: u64,
    max_frames: usize,
    max_bytes: usize,
    out_packed: *mut RutisBytes,
    out_err: *mut *mut RutisError,
) -> i32 {
    unsafe { clear_err(out_err) };
    let res = catch_ffi(|| {
        if out_packed.is_null() {
            return Err(OpsError::invalid_params("null out_packed pointer"));
        }
        let ch = dispatcher()
            .registry()
            .get_channel(Owner::DEFAULT, HandleId(channel))?;
        match ch.recv_batch_packed(decode_timeout(timeout_ms), max_frames, max_bytes)? {
            Some(packed) => {
                unsafe { *out_packed = RutisBytes::from_vec(packed) };
                Ok(0)
            }
            None => {
                unsafe { *out_packed = RutisBytes::EMPTY };
                Ok(1)
            }
        }
    });
    finish_status(res, out_err)
}

/// Non-blocking batch drain: returns `0` (`out_packed->len == 0` if empty),
/// `1` on clean EOF, or `-1` on error.
///
/// # Safety
/// `out_packed` must be a valid writable pointer.
#[no_mangle]
pub unsafe extern "C" fn rutis_channel_try_recv_batch(
    channel: u64,
    max_frames: usize,
    max_bytes: usize,
    out_packed: *mut RutisBytes,
    out_err: *mut *mut RutisError,
) -> i32 {
    unsafe { clear_err(out_err) };
    let res = catch_ffi(|| {
        if out_packed.is_null() {
            return Err(OpsError::invalid_params("null out_packed pointer"));
        }
        let ch = dispatcher()
            .registry()
            .get_channel(Owner::DEFAULT, HandleId(channel))?;
        match ch.try_recv_batch_packed(max_frames, max_bytes)? {
            Some(packed) => {
                unsafe { *out_packed = RutisBytes::from_vec(packed) };
                Ok(0)
            }
            None => {
                unsafe { *out_packed = RutisBytes::EMPTY };
                Ok(1)
            }
        }
    });
    finish_status(res, out_err)
}
