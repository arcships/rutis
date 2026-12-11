//! Server-streaming frame envelope (`event` + single terminal `end`).

use std::pin::Pin;

use futures_core::Stream;
use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

use crate::envelope::{ErrorEnvelope, OpsError};

/// Terminal outcome of a [`FrameStream`].
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "snake_case")]
pub enum Outcome {
    Completed,
    Cancelled,
    Errored,
}

/// Wire frame emitted by every `OpMode::Stream` operation.
///
/// `seq` starts at `0` and increments by `1` per frame. Every stream terminates
/// with exactly one [`StreamFrame::End`] frame.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize, JsonSchema)]
#[serde(tag = "type", rename_all = "snake_case")]
pub enum StreamFrame {
    Event {
        seq: u64,
        data: serde_json::Value,
    },
    End {
        seq: u64,
        outcome: Outcome,
        #[serde(skip_serializing_if = "Option::is_none")]
        error: Option<ErrorEnvelope>,
    },
}

/// Boxed async stream of [`StreamFrame`]s.
pub type FrameStream = Pin<Box<dyn Stream<Item = StreamFrame> + Send>>;

/// Construct a [`FrameStream`] that immediately yields one terminal error frame
/// at `seq = 0` and terminates.
pub fn single_error_stream(err: OpsError) -> FrameStream {
    Box::pin(futures_util::stream::once(async move {
        StreamFrame::End {
            seq: 0,
            outcome: Outcome::Errored,
            error: Some(*err.0),
        }
    }))
}
