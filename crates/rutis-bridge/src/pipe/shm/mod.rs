//! Lock-free cross-process shared-memory ring buffer channel (`shm-v1`).
//!
//! Uses an anonymous unlinked POSIX shared-memory mapping (`mmap(MAP_SHARED)`)
//! containing two cache-line-isolated SPSC ring buffers (one per direction)
//! paired with two unidirectional `UnixStream` wakeup sockets for idle sleep
//! and peer-exit detection. When active, framed messages cross between
//! processes with zero syscalls.
//!
//! # Entry Points
//!
//! - [`pair`] / [`pair_with_capacity`]: in-process or post-`fork` paired
//!   [`Channel`](crate::channel::Channel) endpoints.
//! - [`create_cross_process`]: creates the host [`Channel`](crate::channel::Channel)
//!   together with the peer `OwnedFd` (backing shared memory) and peer
//!   `(send_wake, recv_wake)` `UnixStream`s to pass across `exec` or `SCM_RIGHTS`.
//! - [`attach_peer`]: maps the peer endpoint from `shm_fd` (borrowed only during
//!   `mmap`) and takes ownership of `(send_wake, recv_wake)`.
//!
//! Available on Unix targets (`#[cfg(unix)]`). See
//! `docs/guide/c-abi-and-shm.md` and `docs/guide/c-abi-and-shm.en.md`.

#![cfg(unix)]

use std::io;
use std::net::Shutdown;
use std::os::fd::{AsRawFd, OwnedFd, RawFd};
use std::os::unix::net::UnixStream;
use std::ptr::{self, NonNull};
use std::sync::atomic::{AtomicU32, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};

mod ring;
use crate::channel::{Channel, ChannelError, Close, Closer};
use ring::{ShmReceiver, ShmSender};

const MAGIC: u64 = 0x5255_5449_5353_484D; // "RUTISSHM"
const VERSION: u32 = 1;
const HEADER_SIZE: usize = 4096;
/// Default per-direction ring capacity: 8 MiB (power of two; demand-paged so
/// small sessions fault only a few 4 KiB pages).
pub const DEFAULT_RING_CAP: usize = 8 << 20;
pub(super) const SPIN_ITERS: u32 = 2000;
const REASON_CAP: usize = 1024;

pub(super) const CLOSED_OPEN: u32 = 0;
pub(super) const CLOSED_DONE: u32 = 1;
const CLOSED_REPLACED: u32 = 2;
const CLOSED_REJECTED: u32 = 3;

#[repr(C, align(64))]
pub(super) struct ProducerLine {
    pub(super) write_pos: AtomicU64,
    pub(super) writer_sleeping: AtomicU32,
    pub(super) closed: AtomicU32,
}

#[repr(C, align(64))]
pub(super) struct ConsumerLine {
    pub(super) read_pos: AtomicU64,
    pub(super) reader_sleeping: AtomicU32,
}

#[repr(C)]
struct ShmHeader {
    magic: u64,
    version: u32,
    ring_cap: u32,
    _pad0: [u8; 48],
    ring0_prod: ProducerLine,
    ring0_cons: ConsumerLine,
    ring1_prod: ProducerLine,
    ring1_cons: ConsumerLine,
    close_reason_len: AtomicU32,
    _pad1: [u8; 60],
    close_reason: [u8; REASON_CAP],
}

const _: () = assert!(std::mem::size_of::<ShmHeader>() <= HEADER_SIZE);

pub(super) struct Mapping {
    ptr: NonNull<u8>,
    len: usize,
    pub(super) ring_cap: usize,
    /// Kept alive only to allow fd duplication if needed; unlinked on creation.
    _fd: Option<OwnedFd>,
}

// SAFETY: `Mapping` owns an `mmap(MAP_SHARED)` region accessed exclusively
// through atomic header indices and SPSC-synchronized ring slices.
unsafe impl Send for Mapping {}
unsafe impl Sync for Mapping {}

impl Drop for Mapping {
    fn drop(&mut self) {
        // SAFETY: `ptr` and `len` came from a successful `libc::mmap`.
        unsafe {
            libc::munmap(self.ptr.as_ptr().cast(), self.len);
        }
    }
}

impl Mapping {
    fn create(ring_cap: usize) -> io::Result<(Arc<Self>, OwnedFd)> {
        assert!(ring_cap.is_power_of_two() && ring_cap >= 4096);
        let len = HEADER_SIZE + ring_cap * 2;
        let file = tempfile::tempfile()?;
        file.set_len(len as u64)?;
        let dup = file.try_clone()?;
        let fd: OwnedFd = file.into();
        let dup_fd: OwnedFd = dup.into();
        let ptr = mmap_rw(fd.as_raw_fd(), len)?;
        let mapping = Arc::new(Self {
            ptr,
            len,
            ring_cap,
            _fd: Some(fd),
        });
        let hdr = mapping.header();
        // SAFETY: exclusive initialization before sharing the mapping.
        unsafe {
            let h = ptr.as_ptr().cast::<ShmHeader>();
            (*h).magic = MAGIC;
            (*h).version = VERSION;
            (*h).ring_cap = ring_cap as u32;
        }
        hdr.ring0_prod.write_pos.store(0, Ordering::Relaxed);
        hdr.ring0_prod.writer_sleeping.store(0, Ordering::Relaxed);
        hdr.ring0_prod.closed.store(CLOSED_OPEN, Ordering::Relaxed);
        hdr.ring0_cons.read_pos.store(0, Ordering::Relaxed);
        hdr.ring0_cons.reader_sleeping.store(0, Ordering::Relaxed);
        hdr.ring1_prod.write_pos.store(0, Ordering::Relaxed);
        hdr.ring1_prod.writer_sleeping.store(0, Ordering::Relaxed);
        hdr.ring1_prod.closed.store(CLOSED_OPEN, Ordering::Relaxed);
        hdr.ring1_cons.read_pos.store(0, Ordering::Relaxed);
        hdr.ring1_cons.reader_sleeping.store(0, Ordering::Relaxed);
        hdr.close_reason_len.store(0, Ordering::Release);
        Ok((mapping, dup_fd))
    }

    fn attach(fd: RawFd) -> io::Result<Arc<Self>> {
        let mut st = std::mem::MaybeUninit::<libc::stat>::uninit();
        if unsafe { libc::fstat(fd, st.as_mut_ptr()) } != 0 {
            return Err(io::Error::last_os_error());
        }
        let len = unsafe { st.assume_init().st_size } as usize;
        if len < HEADER_SIZE + 8192 {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "shared memory region too small",
            ));
        }
        let ptr = mmap_rw(fd, len)?;
        let header = unsafe { &*ptr.as_ptr().cast::<ShmHeader>() };
        if header.magic != MAGIC || header.version != VERSION {
            unsafe {
                libc::munmap(ptr.as_ptr().cast(), len);
            }
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "invalid shared memory header",
            ));
        }
        let ring_cap = header.ring_cap as usize;
        if !ring_cap.is_power_of_two() || HEADER_SIZE + ring_cap * 2 != len {
            unsafe {
                libc::munmap(ptr.as_ptr().cast(), len);
            }
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "corrupted shared memory ring geometry",
            ));
        }
        Ok(Arc::new(Self {
            ptr,
            len,
            ring_cap,
            _fd: None,
        }))
    }

    #[inline]
    fn header(&self) -> &ShmHeader {
        // SAFETY: header resides at offset 0 of a valid `>= HEADER_SIZE` mapping.
        unsafe { &*self.ptr.as_ptr().cast::<ShmHeader>() }
    }

    #[inline]
    pub(super) fn ring_ptrs(&self, dir: usize) -> (&ProducerLine, &ConsumerLine, *mut u8) {
        let h = self.header();
        if dir == 0 {
            let data = unsafe { self.ptr.as_ptr().add(HEADER_SIZE) };
            (&h.ring0_prod, &h.ring0_cons, data)
        } else {
            let data = unsafe { self.ptr.as_ptr().add(HEADER_SIZE + self.ring_cap) };
            (&h.ring1_prod, &h.ring1_cons, data)
        }
    }

    pub(super) fn read_close_error(&self, code: u32) -> ChannelError {
        match code {
            CLOSED_REPLACED => ChannelError::Closed {
                reason: "replaced by a new connection".into(),
            },
            CLOSED_REJECTED => {
                let h = self.header();
                let len = (h.close_reason_len.load(Ordering::Acquire) as usize).min(REASON_CAP);
                let reason = String::from_utf8_lossy(&h.close_reason[..len]).into_owned();
                ChannelError::Rejected {
                    reason: format!("rejected: {reason}"),
                }
            }
            _ => ChannelError::Closed {
                reason: "the channel is closed".into(),
            },
        }
    }

    fn mark_closed(&self, why: &Close) {
        let h = self.header();
        let code = match why {
            Close::Done => CLOSED_DONE,
            Close::Replaced => CLOSED_REPLACED,
            Close::Rejected(reason) => {
                let bytes = reason.as_bytes();
                let n = bytes.len().min(REASON_CAP);
                // Write reason only if we win the first-close race.
                if h.close_reason_len
                    .compare_exchange(0, n as u32, Ordering::AcqRel, Ordering::Acquire)
                    .is_ok()
                {
                    unsafe {
                        let dst = self.ptr.as_ptr().cast::<ShmHeader>();
                        ptr::copy_nonoverlapping(
                            bytes.as_ptr(),
                            (*dst).close_reason.as_mut_ptr(),
                            n,
                        );
                    }
                }
                CLOSED_REJECTED
            }
        };
        let _ = h.ring0_prod.closed.compare_exchange(
            CLOSED_OPEN,
            code,
            Ordering::SeqCst,
            Ordering::Acquire,
        );
        let _ = h.ring1_prod.closed.compare_exchange(
            CLOSED_OPEN,
            code,
            Ordering::SeqCst,
            Ordering::Acquire,
        );
    }
}

fn mmap_rw(fd: RawFd, len: usize) -> io::Result<NonNull<u8>> {
    // SAFETY: valid open fd of size `len`, mapped read/write shared.
    let ptr = unsafe {
        libc::mmap(
            ptr::null_mut(),
            len,
            libc::PROT_READ | libc::PROT_WRITE,
            libc::MAP_SHARED,
            fd,
            0,
        )
    };
    if ptr == libc::MAP_FAILED {
        return Err(io::Error::last_os_error());
    }
    Ok(NonNull::new(ptr.cast::<u8>()).expect("mmap returned non-null"))
}

fn no_sigpipe(stream: &UnixStream) {
    #[cfg(target_os = "macos")]
    {
        let on: libc::c_int = 1;
        // SAFETY: valid open UnixStream fd with stack-allocated c_int.
        unsafe {
            libc::setsockopt(
                stream.as_raw_fd(),
                libc::SOL_SOCKET,
                libc::SO_NOSIGPIPE,
                (&on as *const libc::c_int).cast(),
                std::mem::size_of::<libc::c_int>() as libc::socklen_t,
            );
        }
    }
    #[cfg(not(target_os = "macos"))]
    let _ = stream;
}

#[inline]
pub(super) fn wake_signal(stream: &UnixStream) {
    let byte: u8 = 1;
    #[cfg(target_os = "linux")]
    let flags = libc::MSG_DONTWAIT | libc::MSG_NOSIGNAL;
    #[cfg(not(target_os = "linux"))]
    let flags = libc::MSG_DONTWAIT;
    // SAFETY: valid open fd and 1-byte stack buffer; non-blocking wake byte.
    unsafe {
        libc::send(stream.as_raw_fd(), (&byte as *const u8).cast(), 1, flags);
    }
}

/// Create a paired set of shared-memory channels (both endpoints in this
/// process, or one passed across `fork`/fd-passing).
pub fn pair() -> io::Result<(Channel, Channel)> {
    pair_with_capacity(DEFAULT_RING_CAP)
}

/// Create a paired set of shared-memory channels with a specific power-of-two
/// per-direction ring capacity.
pub fn pair_with_capacity(ring_cap: usize) -> io::Result<(Channel, Channel)> {
    let (mapping, _dup) = Mapping::create(ring_cap)?;
    let (r0_a, r0_b) = UnixStream::pair()?;
    let (r1_a, r1_b) = UnixStream::pair()?;
    let ch_a = build_endpoint(mapping.clone(), 0, r0_a, r1_a, ring_cap - 4)?;
    let ch_b = build_endpoint(mapping, 1, r1_b, r0_b, ring_cap - 4)?;
    Ok((ch_a, ch_b))
}

/// Create the host endpoint of a cross-process shared-memory channel along
/// with the shared-memory `OwnedFd` and peer `(send_wake, recv_wake)` sockets.
pub fn create_cross_process(
    ring_cap: usize,
) -> io::Result<(Channel, OwnedFd, UnixStream, UnixStream)> {
    let (mapping, peer_fd) = Mapping::create(ring_cap)?;
    let (r0_host, r0_peer) = UnixStream::pair()?;
    let (r1_host, r1_peer) = UnixStream::pair()?;
    let ch = build_endpoint(mapping, 0, r0_host, r1_host, ring_cap - 4)?;
    Ok((ch, peer_fd, r1_peer, r0_peer))
}

/// Attach the peer endpoint of a cross-process shared-memory channel from the
/// inherited/passed `shm_fd` and wakeup `UnixStream`s (`send_wake`, `recv_wake`).
pub fn attach_peer(
    shm_fd: RawFd,
    send_wake: UnixStream,
    recv_wake: UnixStream,
) -> io::Result<Channel> {
    let mapping = Mapping::attach(shm_fd)?;
    let max_msg = mapping.ring_cap - 4;
    build_endpoint(mapping, 1, send_wake, recv_wake, max_msg)
}

fn build_endpoint(
    mapping: Arc<Mapping>,
    send_dir: usize,
    send_wake: UnixStream,
    recv_wake: UnixStream,
    max_message: usize,
) -> io::Result<Channel> {
    let recv_dir = 1 - send_dir;
    send_wake.set_nonblocking(false)?;
    recv_wake.set_nonblocking(false)?;
    no_sigpipe(&send_wake);
    no_sigpipe(&recv_wake);
    let close_send = send_wake.try_clone()?;
    let close_recv = recv_wake.try_clone()?;
    let own_closed = Arc::new(AtomicU32::new(0));
    let closer = Arc::new(ShmCloser {
        mapping: mapping.clone(),
        wakes: Mutex::new(Some((close_send, close_recv))),
        own_closed: own_closed.clone(),
    });
    Ok(Channel {
        sender: Box::new(ShmSender {
            mapping: mapping.clone(),
            dir: send_dir,
            wake: send_wake,
            max_message,
            closer: closer.clone(),
        }),
        receiver: Box::new(ShmReceiver {
            mapping,
            dir: recv_dir,
            wake: recv_wake,
            own_closed,
        }),
        closer,
    })
}

pub(super) struct ShmCloser {
    mapping: Arc<Mapping>,
    wakes: Mutex<Option<(UnixStream, UnixStream)>>,
    own_closed: Arc<AtomicU32>,
}

impl Closer for ShmCloser {
    fn close(&self, why: Close) {
        self.own_closed.store(1, Ordering::SeqCst);
        self.mapping.mark_closed(&why);
        if let Some((a, b)) = self.wakes.lock().unwrap().take() {
            let _ = a.shutdown(Shutdown::Both);
            let _ = b.shutdown(Shutdown::Both);
        }
    }
}

impl Drop for ShmCloser {
    fn drop(&mut self) {
        self.close(Close::Done);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn shm_meets_the_channel_contract() {
        crate::channel::testing::contract(|| pair().unwrap());
    }

    #[test]
    fn shm_refuses_messages_over_limit() {
        let (a, b) = pair_with_capacity(4096).unwrap();
        crate::channel::testing::size_limit((a, b), 4096 - 4);
    }

    #[test]
    fn shm_wraps_around_ring_cleanly() {
        let (mut a, mut b) = pair_with_capacity(4096).unwrap();
        let handle = std::thread::spawn(move || {
            for i in 0u32..500 {
                let msg = b.receiver.recv().unwrap().unwrap();
                assert_eq!(msg.len(), 77);
                assert_eq!(msg[0], (i & 0xFF) as u8);
            }
        });
        for i in 0u32..500 {
            let mut payload = vec![(i & 0xFF) as u8; 77];
            payload[76] = ((i >> 8) & 0xFF) as u8;
            a.sender.send(&payload).unwrap();
        }
        handle.join().unwrap();
    }
}
