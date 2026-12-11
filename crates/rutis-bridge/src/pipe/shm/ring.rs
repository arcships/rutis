use std::io::{self, Read};
use std::os::unix::net::UnixStream;
use std::ptr;
use std::sync::atomic::{fence, AtomicU32, Ordering};
use std::sync::Arc;

use crate::channel::{ChannelError, Close, Closer, Receiver, Sender};

use super::{wake_signal, Mapping, ShmCloser, CLOSED_DONE, CLOSED_OPEN, SPIN_ITERS};

pub(super) struct ShmSender {
    pub(super) mapping: Arc<Mapping>,
    pub(super) dir: usize,
    pub(super) wake: UnixStream,
    pub(super) max_message: usize,
    pub(super) closer: Arc<ShmCloser>,
}

impl ShmSender {
    #[inline]
    fn write_ring_bytes(data: *mut u8, cap: usize, pos: u64, src: &[u8]) {
        let mask = cap - 1;
        let offset = (pos as usize) & mask;
        let first = src.len().min(cap - offset);
        unsafe {
            ptr::copy_nonoverlapping(src.as_ptr(), data.add(offset), first);
            if src.len() > first {
                ptr::copy_nonoverlapping(src.as_ptr().add(first), data, src.len() - first);
            }
        }
    }

    #[inline]
    fn check_space(&self, write_pos: u64, needed: usize) -> Result<bool, ChannelError> {
        let (prod, cons, _) = self.mapping.ring_ptrs(self.dir);
        let closed = prod.closed.load(Ordering::Acquire);
        if closed != CLOSED_OPEN {
            return Err(self.mapping.read_close_error(closed));
        }
        let read_pos = cons.read_pos.load(Ordering::Acquire);
        Ok(self.mapping.ring_cap - (write_pos.wrapping_sub(read_pos) as usize) >= needed)
    }

    fn wait_space(&mut self, needed: usize) -> Result<u64, ChannelError> {
        let (prod, _, _) = self.mapping.ring_ptrs(self.dir);
        let write_pos = prod.write_pos.load(Ordering::Relaxed);
        loop {
            if self.check_space(write_pos, needed)? {
                return Ok(write_pos);
            }
            for _ in 0..SPIN_ITERS {
                std::hint::spin_loop();
                if self.check_space(write_pos, needed)? {
                    return Ok(write_pos);
                }
            }
            prod.writer_sleeping.store(1, Ordering::Release);
            fence(Ordering::SeqCst);
            match self.check_space(write_pos, needed) {
                Ok(true) => {
                    prod.writer_sleeping.store(0, Ordering::Release);
                    return Ok(write_pos);
                }
                Err(err) => {
                    prod.writer_sleeping.store(0, Ordering::Release);
                    return Err(err);
                }
                Ok(false) => {}
            }
            let mut drain = [0u8; 64];
            let wake = self.wake.read(&mut drain);
            prod.writer_sleeping.store(0, Ordering::Release);
            match wake {
                Ok(0) => {
                    let code = prod.closed.load(Ordering::Acquire);
                    return Err(self.mapping.read_close_error(code));
                }
                Ok(_) => {}
                Err(e) if e.kind() == io::ErrorKind::Interrupted => {}
                Err(_) => {
                    let code = prod.closed.load(Ordering::Acquire);
                    return Err(self.mapping.read_close_error(code));
                }
            }
        }
    }

    #[inline]
    fn notify_reader(&mut self) {
        let (_, cons, _) = self.mapping.ring_ptrs(self.dir);
        fence(Ordering::SeqCst);
        if cons.reader_sleeping.load(Ordering::Acquire) != 0 {
            wake_signal(&self.wake);
        }
    }
}

impl Sender for ShmSender {
    fn send(&mut self, message: &[u8]) -> Result<(), ChannelError> {
        if message.len() > self.max_message {
            self.closer.close(Close::Done);
            return Err(ChannelError::Closed {
                reason: format!(
                    "message of {} bytes exceeds the limit of {}",
                    message.len(),
                    self.max_message
                ),
            });
        }
        let needed = 4 + message.len();
        let write_pos = self.wait_space(needed)?;
        let cap = self.mapping.ring_cap;
        let (prod, _, data) = self.mapping.ring_ptrs(self.dir);
        let header = (message.len() as u32).to_le_bytes();
        Self::write_ring_bytes(data, cap, write_pos, &header);
        Self::write_ring_bytes(data, cap, write_pos + 4, message);
        prod.write_pos
            .store(write_pos + needed as u64, Ordering::Release);
        self.notify_reader();
        Ok(())
    }

    fn send_batch(&mut self, messages: &[&[u8]]) -> Result<(), ChannelError> {
        if messages.is_empty() {
            return Ok(());
        }
        if messages.len() == 1 {
            return self.send(messages[0]);
        }
        let cap = self.mapping.ring_cap;
        let mut idx = 0usize;
        while idx < messages.len() {
            let first = messages[idx];
            if first.len() > self.max_message {
                self.closer.close(Close::Done);
                return Err(ChannelError::Closed {
                    reason: format!(
                        "message of {} bytes exceeds the limit of {}",
                        first.len(),
                        self.max_message
                    ),
                });
            }
            let mut total = 4 + first.len();
            let mut end = idx + 1;
            while end < messages.len() {
                let next_len = 4 + messages[end].len();
                if messages[end].len() > self.max_message || total + next_len > cap {
                    break;
                }
                total += next_len;
                end += 1;
            }
            let mut write_pos = self.wait_space(total)?;
            let (prod, _, data) = self.mapping.ring_ptrs(self.dir);
            for msg in &messages[idx..end] {
                let header = (msg.len() as u32).to_le_bytes();
                Self::write_ring_bytes(data, cap, write_pos, &header);
                Self::write_ring_bytes(data, cap, write_pos + 4, msg);
                write_pos += 4 + msg.len() as u64;
            }
            prod.write_pos.store(write_pos, Ordering::Release);
            self.notify_reader();
            idx = end;
        }
        Ok(())
    }

    fn max_message(&self) -> Option<usize> {
        Some(self.max_message)
    }

    fn supports_binary_framing(&self) -> bool {
        true
    }
}

pub(super) struct ShmReceiver {
    pub(super) mapping: Arc<Mapping>,
    pub(super) dir: usize,
    pub(super) wake: UnixStream,
    pub(super) own_closed: Arc<AtomicU32>,
}

impl ShmReceiver {
    #[inline]
    fn read_ring_bytes(data: *mut u8, cap: usize, pos: u64, dst: &mut [u8]) {
        let mask = cap - 1;
        let offset = (pos as usize) & mask;
        let first = dst.len().min(cap - offset);
        unsafe {
            ptr::copy_nonoverlapping(data.add(offset), dst.as_mut_ptr(), first);
            if dst.len() > first {
                ptr::copy_nonoverlapping(data, dst.as_mut_ptr().add(first), dst.len() - first);
            }
        }
    }

    #[inline]
    fn poll_available(&self, read_pos: u64) -> Result<Option<Option<u64>>, ChannelError> {
        if self.own_closed.load(Ordering::Acquire) != 0 {
            return Err(ChannelError::Closed {
                reason: "closed here".into(),
            });
        }
        let (prod, _, _) = self.mapping.ring_ptrs(self.dir);
        let write_pos = prod.write_pos.load(Ordering::Acquire);
        if write_pos.wrapping_sub(read_pos) >= 4 {
            return Ok(Some(Some(write_pos)));
        }
        let closed = prod.closed.load(Ordering::Acquire);
        if closed != CLOSED_OPEN {
            return match closed {
                CLOSED_DONE => Ok(Some(None)),
                other => Err(self.mapping.read_close_error(other)),
            };
        }
        Ok(None)
    }

    fn wait_available(&mut self, read_pos: u64) -> Result<Option<u64>, ChannelError> {
        let (prod, cons, _) = self.mapping.ring_ptrs(self.dir);
        loop {
            if let Some(res) = self.poll_available(read_pos)? {
                return Ok(res);
            }
            for _ in 0..SPIN_ITERS {
                std::hint::spin_loop();
                if let Some(res) = self.poll_available(read_pos)? {
                    return Ok(res);
                }
            }
            cons.reader_sleeping.store(1, Ordering::Release);
            fence(Ordering::SeqCst);
            match self.poll_available(read_pos) {
                Ok(Some(res)) => {
                    cons.reader_sleeping.store(0, Ordering::Release);
                    return Ok(res);
                }
                Err(err) => {
                    cons.reader_sleeping.store(0, Ordering::Release);
                    return Err(err);
                }
                Ok(None) => {}
            }
            let mut drain = [0u8; 64];
            let wake = self.wake.read(&mut drain);
            cons.reader_sleeping.store(0, Ordering::Release);
            match wake {
                Ok(0) => {
                    if let Some(res) = self.poll_available(read_pos)? {
                        return Ok(res);
                    }
                    return Ok(None);
                }
                Ok(_) => {}
                Err(e) if e.kind() == io::ErrorKind::Interrupted => {}
                Err(_) => {
                    if let Some(res) = self.poll_available(read_pos)? {
                        return Ok(res);
                    }
                    let code = prod.closed.load(Ordering::Acquire);
                    return match code {
                        CLOSED_DONE => Ok(None),
                        other => Err(self.mapping.read_close_error(other)),
                    };
                }
            }
        }
    }
}

impl Receiver for ShmReceiver {
    fn recv(&mut self) -> Result<Option<Vec<u8>>, ChannelError> {
        let cap = self.mapping.ring_cap;
        let (_, cons, _) = self.mapping.ring_ptrs(self.dir);
        let read_pos = cons.read_pos.load(Ordering::Relaxed);
        let Some(write_pos) = self.wait_available(read_pos)? else {
            return Ok(None);
        };
        let (prod, cons, data) = self.mapping.ring_ptrs(self.dir);
        let mut header = [0u8; 4];
        Self::read_ring_bytes(data, cap, read_pos, &mut header);
        let len = u32::from_le_bytes(header) as usize;
        if len > cap - 4 || write_pos.wrapping_sub(read_pos) < (4 + len) as u64 {
            return Err(ChannelError::Closed {
                reason: "corrupted shared memory frame length".into(),
            });
        }
        let mut msg = vec![0u8; len];
        Self::read_ring_bytes(data, cap, read_pos + 4, &mut msg);
        cons.read_pos
            .store(read_pos + 4 + len as u64, Ordering::Release);
        fence(Ordering::SeqCst);
        if prod.writer_sleeping.load(Ordering::Acquire) != 0 {
            wake_signal(&self.wake);
        }
        Ok(Some(msg))
    }

    fn supports_binary_framing(&self) -> bool {
        true
    }
}
