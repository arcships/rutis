//! Unix shared-memory ring buffer C-ABI bindings (`rutis_shm_*`).

use std::os::fd::FromRawFd;
use std::os::unix::net::UnixStream;
use std::ptr;
use std::slice;
use std::sync::Mutex;

use rutis_bridge::channel::{Channel, Close};
use rutis_bridge::pipe::shm;

use crate::{
    set_last_error, RutisBuf, RUTIS_ERR_CLOSED, RUTIS_ERR_NULL, RUTIS_ERR_RUNTIME, RUTIS_NO_RESULT,
    RUTIS_OK,
};

pub struct RutisShmChannel {
    sender: Mutex<Box<dyn rutis_bridge::channel::Sender>>,
    receiver: Mutex<Box<dyn rutis_bridge::channel::Receiver>>,
    closer: std::sync::Arc<dyn rutis_bridge::channel::Closer>,
}

impl RutisShmChannel {
    fn from_channel(ch: Channel) -> *mut Self {
        Box::into_raw(Box::new(Self {
            sender: Mutex::new(ch.sender),
            receiver: Mutex::new(ch.receiver),
            closer: ch.closer,
        }))
    }
}

/// Create a connected pair of shared-memory ring channels.
///
/// # Safety
/// `out_a` and `out_b` must be valid, non-null writable pointers.
#[no_mangle]
pub unsafe extern "C" fn rutis_shm_pair(
    out_a: *mut *mut RutisShmChannel,
    out_b: *mut *mut RutisShmChannel,
) -> i32 {
    if out_a.is_null() || out_b.is_null() {
        set_last_error("null output pointer");
        return RUTIS_ERR_NULL;
    }
    match shm::pair() {
        Ok((a, b)) => {
            unsafe {
                *out_a = RutisShmChannel::from_channel(a);
                *out_b = RutisShmChannel::from_channel(b);
            }
            RUTIS_OK
        }
        Err(e) => {
            set_last_error(format!("failed to create shm pair: {e}"));
            RUTIS_ERR_RUNTIME
        }
    }
}

/// Attach the peer endpoint of a cross-process shared-memory channel.
///
/// # Safety
/// `shm_fd` must be a valid open shared-memory fd and `send_wake_fd` /
/// `recv_wake_fd` must be valid, owned Unix stream descriptors transferred to
/// this channel.
#[no_mangle]
pub unsafe extern "C" fn rutis_shm_attach(
    shm_fd: i32,
    send_wake_fd: i32,
    recv_wake_fd: i32,
) -> *mut RutisShmChannel {
    if shm_fd < 0 || send_wake_fd < 0 || recv_wake_fd < 0 {
        set_last_error("invalid negative file descriptor");
        return ptr::null_mut();
    }
    let send_wake = unsafe { UnixStream::from_raw_fd(send_wake_fd) };
    let recv_wake = unsafe { UnixStream::from_raw_fd(recv_wake_fd) };
    match shm::attach_peer(shm_fd, send_wake, recv_wake) {
        Ok(ch) => RutisShmChannel::from_channel(ch),
        Err(e) => {
            set_last_error(format!("failed to attach shm peer: {e}"));
            ptr::null_mut()
        }
    }
}

/// Send a single framed message over `ch`.
///
/// # Safety
/// `ch` must be a live [`RutisShmChannel`] and `data` readable for `len` bytes.
#[no_mangle]
pub unsafe extern "C" fn rutis_shm_send(
    ch: *mut RutisShmChannel,
    data: *const u8,
    len: usize,
) -> i32 {
    let Some(ch) = (unsafe { ch.as_ref() }) else {
        set_last_error("null RutisShmChannel");
        return RUTIS_ERR_NULL;
    };
    let slice = if len == 0 {
        &[]
    } else if data.is_null() {
        set_last_error("null data pointer with non-zero length");
        return RUTIS_ERR_NULL;
    } else {
        unsafe { slice::from_raw_parts(data, len) }
    };
    match ch.sender.lock().unwrap().send(slice) {
        Ok(()) => RUTIS_OK,
        Err(e) => {
            set_last_error(e.to_string());
            RUTIS_ERR_CLOSED
        }
    }
}

/// Receive the next framed message from `ch` into `out_msg`.
///
/// # Safety
/// `ch` must be live and `out_msg` a valid writable pointer.
#[no_mangle]
pub unsafe extern "C" fn rutis_shm_recv(ch: *mut RutisShmChannel, out_msg: *mut RutisBuf) -> i32 {
    let Some(ch) = (unsafe { ch.as_ref() }) else {
        set_last_error("null RutisShmChannel");
        return RUTIS_ERR_NULL;
    };
    if out_msg.is_null() {
        set_last_error("null out_msg pointer");
        return RUTIS_ERR_NULL;
    }
    match ch.receiver.lock().unwrap().recv() {
        Ok(Some(msg)) => {
            unsafe { *out_msg = RutisBuf::from_vec(msg) };
            RUTIS_OK
        }
        Ok(None) => {
            unsafe { *out_msg = RutisBuf::EMPTY };
            RUTIS_NO_RESULT
        }
        Err(e) => {
            unsafe { *out_msg = RutisBuf::EMPTY };
            set_last_error(e.to_string());
            RUTIS_ERR_CLOSED
        }
    }
}

/// Close `ch`, waking any blocked sender or receiver.
///
/// # Safety
/// `ch` must be null or a live [`RutisShmChannel`].
#[no_mangle]
pub unsafe extern "C" fn rutis_shm_close(ch: *mut RutisShmChannel) {
    if let Some(ch) = unsafe { ch.as_ref() } {
        ch.closer.close(Close::Done);
    }
}

/// Close and free `ch`.
///
/// # Safety
/// `ch` must be null or a live [`RutisShmChannel`] not used concurrently and
/// not previously freed.
#[no_mangle]
pub unsafe extern "C" fn rutis_shm_free(ch: *mut RutisShmChannel) {
    if !ch.is_null() {
        let ch = unsafe { Box::from_raw(ch) };
        ch.closer.close(Close::Done);
        drop(ch);
    }
}
