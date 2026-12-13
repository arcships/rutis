//! Batched binary channel data plane (`[u32_le len][bytes]...`) and
//! `memory::pair` / `pipe::shm` channel management.

use std::sync::{Arc, Mutex};
use std::time::Duration;

use rutis_bridge::channel::{Closer, Receiver, RecvIntoOutcome, RecvOutcome, Sender};
use rutis_bridge::{Channel, Close};
use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

use crate::envelope::{codes, OpsError};
use crate::handle::HandleId;

/// Default maximum frames drained per batch FFI crossing.
pub const MAX_BATCH_FRAMES: usize = 64;

/// Default maximum payload bytes drained per batch FFI crossing (8 MiB).
pub const MAX_BATCH_BYTES: usize = 8 << 20;

/// Pack ordered binary frames into contiguous `[u32_le len][bytes]...` format.
pub fn pack_batch(frames: &[&[u8]]) -> Vec<u8> {
    let total: usize = frames.iter().map(|f| 4 + f.len()).sum();
    let mut out = Vec::with_capacity(total);
    for frame in frames {
        out.extend_from_slice(&(frame.len() as u32).to_le_bytes());
        out.extend_from_slice(frame);
    }
    out
}

/// Unpack a contiguous `[u32_le len][bytes]...` buffer into zero-copy frame
/// slices.
pub fn unpack_batch(buf: &[u8]) -> Result<Vec<&[u8]>, OpsError> {
    let mut out = Vec::new();
    let mut pos = 0usize;
    while pos < buf.len() {
        if buf.len() - pos < 4 {
            return Err(OpsError::invalid_params(
                "truncated u32 frame header in packed batch",
            ));
        }
        let len = u32::from_le_bytes(buf[pos..pos + 4].try_into().unwrap()) as usize;
        pos += 4;
        if buf.len() - pos < len {
            return Err(OpsError::invalid_params(format!(
                "truncated frame payload in packed batch: expected {len} bytes, remaining {}",
                buf.len() - pos
            )));
        }
        out.push(&buf[pos..pos + len]);
        pos += len;
    }
    Ok(out)
}

/// Thread-safe handle wrapper around one [`rutis_bridge::Channel`] endpoint.
///
/// `sender` and `receiver` occupy independent mutexes so full-duplex concurrent
/// send and receive threads never contend on each other.
pub struct ManagedChannel {
    sender: Mutex<Option<Box<dyn Sender>>>,
    receiver: Mutex<Option<Box<dyn Receiver>>>,
    closer: Arc<dyn Closer>,
}

impl std::fmt::Debug for ManagedChannel {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("ManagedChannel").finish_non_exhaustive()
    }
}

impl ManagedChannel {
    pub fn new(channel: Channel) -> Self {
        Self {
            sender: Mutex::new(Some(channel.sender)),
            receiver: Mutex::new(Some(channel.receiver)),
            closer: channel.closer,
        }
    }

    pub fn take_channel(&self) -> Result<Channel, OpsError> {
        let sender = self.sender.lock().unwrap().take().ok_or_else(taken_err)?;
        let receiver = self.receiver.lock().unwrap().take().ok_or_else(taken_err)?;
        Ok(Channel {
            sender,
            receiver,
            closer: self.closer.clone(),
        })
    }

    pub fn send(&self, frame: &[u8]) -> Result<(), OpsError> {
        let mut guard = self.sender.lock().unwrap();
        let sender = guard.as_mut().ok_or_else(taken_err)?;
        sender.send(frame).map_err(OpsError::from_channel)
    }

    pub fn send_batch_packed(&self, packed: &[u8]) -> Result<usize, OpsError> {
        let slices = unpack_batch(packed)?;
        if slices.is_empty() {
            return Ok(0);
        }
        let mut guard = self.sender.lock().unwrap();
        let sender = guard.as_mut().ok_or_else(taken_err)?;
        sender.send_batch(&slices).map_err(OpsError::from_channel)?;
        Ok(slices.len())
    }

    pub fn recv(&self, timeout: Option<Duration>) -> Result<Option<Vec<u8>>, OpsError> {
        let mut guard = self.receiver.lock().unwrap();
        let receiver = guard.as_mut().ok_or_else(taken_err)?;
        match timeout {
            None => receiver.recv().map_err(OpsError::from_channel),
            Some(limit) => match receiver
                .recv_timeout(limit)
                .map_err(OpsError::from_channel)?
            {
                RecvOutcome::Frame(bytes) => Ok(Some(bytes)),
                RecvOutcome::Closed => Ok(None),
                RecvOutcome::Timeout => Err(timeout_err()),
            },
        }
    }

    pub fn recv_into(
        &self,
        dst: &mut [u8],
        timeout: Option<Duration>,
    ) -> Result<RecvIntoOutcome, OpsError> {
        let mut guard = self.receiver.lock().unwrap();
        let receiver = guard.as_mut().ok_or_else(taken_err)?;
        receiver
            .recv_into(dst, timeout)
            .map_err(OpsError::from_channel)
    }

    /// Block up to `timeout` for the first frame, then immediately drain any
    /// additional queued frames up to `max_frames` / `max_bytes` without
    /// waiting to coalesce.
    pub fn recv_batch_packed(
        &self,
        timeout: Option<Duration>,
        max_frames: usize,
        max_bytes: usize,
    ) -> Result<Option<Vec<u8>>, OpsError> {
        let cap_frames = max_frames.max(1);
        let cap_bytes = max_bytes.max(4);
        let mut guard = self.receiver.lock().unwrap();
        let receiver = guard.as_mut().ok_or_else(taken_err)?;

        let first = match timeout {
            None => receiver
                .recv()
                .map_err(OpsError::from_channel)?
                .map_or(RecvOutcome::Closed, RecvOutcome::Frame),
            Some(limit) => receiver
                .recv_timeout(limit)
                .map_err(OpsError::from_channel)?,
        };
        let first_bytes = match first {
            RecvOutcome::Closed => return Ok(None),
            RecvOutcome::Timeout => return Err(timeout_err()),
            RecvOutcome::Frame(b) => b,
        };

        let mut packed = Vec::with_capacity(4 + first_bytes.len());
        append_packed(&mut packed, &first_bytes);
        let mut count = 1usize;

        while count < cap_frames && packed.len() < cap_bytes {
            match receiver.try_recv() {
                Ok(RecvOutcome::Frame(next)) => {
                    append_packed(&mut packed, &next);
                    count += 1;
                }
                Ok(RecvOutcome::Timeout | RecvOutcome::Closed) | Err(_) => break,
            }
        }
        Ok(Some(packed))
    }

    /// Non-blocking batch drain: returns `Ok(Some(empty))` when open with zero
    /// ready frames, `Ok(Some(packed))` when frames were drained, or `Ok(None)`
    /// when the channel closed cleanly (`Close::Done`).
    pub fn try_recv_batch_packed(
        &self,
        max_frames: usize,
        max_bytes: usize,
    ) -> Result<Option<Vec<u8>>, OpsError> {
        let cap_frames = max_frames.max(1);
        let cap_bytes = max_bytes.max(4);
        let mut guard = self.receiver.lock().unwrap();
        let receiver = guard.as_mut().ok_or_else(taken_err)?;

        let mut packed = Vec::new();
        let mut count = 0usize;
        while count < cap_frames && (count == 0 || packed.len() < cap_bytes) {
            match receiver.try_recv() {
                Ok(RecvOutcome::Frame(next)) => {
                    append_packed(&mut packed, &next);
                    count += 1;
                }
                Ok(RecvOutcome::Timeout) => return Ok(Some(packed)),
                Ok(RecvOutcome::Closed) => {
                    return if count == 0 {
                        Ok(None)
                    } else {
                        Ok(Some(packed))
                    };
                }
                Err(err) => {
                    return if count == 0 {
                        Err(OpsError::from_channel(err))
                    } else {
                        Ok(Some(packed))
                    };
                }
            }
        }
        Ok(Some(packed))
    }

    pub fn close(&self, why: Close) {
        self.closer.close(why);
    }
}

#[inline]
fn append_packed(dst: &mut Vec<u8>, frame: &[u8]) {
    dst.extend_from_slice(&(frame.len() as u32).to_le_bytes());
    dst.extend_from_slice(frame);
}

fn taken_err() -> OpsError {
    OpsError::new(
        codes::CHANNEL_CLOSED,
        "channel_closed",
        "channel endpoint was transferred to an in-process session",
        false,
        None,
    )
}

pub fn timeout_err() -> OpsError {
    OpsError::new(
        codes::RECV_TIMEOUT,
        "recv_timeout",
        "channel receive timed out",
        true,
        None,
    )
}

#[derive(Debug, Default, Serialize, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
pub struct EmptyRequest {}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "camelCase")]
pub struct ChannelPairResponse {
    pub left: HandleId,
    pub right: HandleId,
}

#[derive(Debug, Default, Serialize, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
pub struct ShmChannelRequest {
    pub ring_capacity: Option<usize>,
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "camelCase")]
pub struct ShmCreateResponse {
    pub host_channel: HandleId,
    pub shm_fd: i32,
    pub peer_send_wake_fd: i32,
    pub peer_recv_wake_fd: i32,
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
pub struct ShmAttachRequest {
    pub shm_fd: i32,
    pub send_wake_fd: i32,
    pub recv_wake_fd: i32,
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "camelCase")]
pub struct SingleChannelResponse {
    pub channel: HandleId,
}

#[derive(Debug, Default, Serialize, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
pub struct ChannelCloseRequest {
    /// `"done"` (default), `"replaced"`, or `"rejected"`.
    pub kind: Option<String>,
    pub reason: Option<String>,
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "camelCase")]
pub struct ChannelCloseResponse {
    pub closed: bool,
}
