//! Structured error envelopes and stable numeric error codes across all FFI
//! bindings.

use rutis_bridge::channel::ChannelError;
use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

/// Stable numeric error codes partitioned into 5 domain ranges.
pub mod codes {
    // 1000..=1999: Dispatch, schema, handle, and cancellation errors.
    pub const INVALID_OP: u32 = 1001;
    pub const INVALID_PARAMS: u32 = 1002;
    pub const INVALID_HANDLE: u32 = 1003;
    pub const MODE_MISMATCH: u32 = 1004;
    pub const ABORTED: u32 = 1005;

    // 2000..=2999: Host and loader lifecycle errors.
    pub const CONFIG_INVALID: u32 = 2001;
    pub const HOST_START_FAILED: u32 = 2002;
    pub const RECONCILE_FAILED: u32 = 2003;
    pub const EDIT_FAILED: u32 = 2004;
    pub const RELOAD_REFUSED: u32 = 2005;
    pub const SHUTDOWN_TIMEOUT: u32 = 2006;
    pub const HOST_CLOSED: u32 = 2007;

    // 3000..=3999: Service and event dispatch errors.
    pub const SERVICE_NOT_FOUND: u32 = 3001;
    pub const NO_METHOD: u32 = 3002;
    pub const BAD_ARGUMENT: u32 = 3003;
    pub const REMOTE_THROWN: u32 = 3004;
    pub const REENTRANT_CALL: u32 = 3005;
    pub const BUFFER_TOO_SMALL: u32 = 3006;

    // 4000..=4999: Transport and channel data-plane errors.
    pub const CHANNEL_CLOSED: u32 = 4001;
    pub const CHANNEL_REJECTED: u32 = 4002;
    pub const HANDSHAKE_FAILED: u32 = 4003;
    pub const SHM_FAILED: u32 = 4004;
    pub const RECV_TIMEOUT: u32 = 4005;

    // 5000..=5999: Internal panic or invariant errors.
    pub const INTERNAL_PANIC: u32 = 5001;
    pub const INTERNAL_ERROR: u32 = 5002;
}

/// Wire-serializable structured error returned across unary calls, terminal
/// stream frames, and C ABI `RutisError` handles.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize, JsonSchema)]
pub struct ErrorEnvelope {
    pub code: u32,
    pub kind: String,
    pub message: String,
    pub retryable: bool,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub details: Option<serde_json::Value>,
}

/// Error wrapper carrying a boxed [`ErrorEnvelope`] (keeps `Result<T, OpsError>` compact).
#[derive(Debug, Clone, PartialEq)]
pub struct OpsError(pub Box<ErrorEnvelope>);

impl std::fmt::Display for OpsError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(f, "[{} {}] {}", self.0.code, self.0.kind, self.0.message)
    }
}

impl std::error::Error for OpsError {}

impl OpsError {
    pub fn new(
        code: u32,
        kind: &'static str,
        message: impl Into<String>,
        retryable: bool,
        details: Option<serde_json::Value>,
    ) -> Self {
        Self(Box::new(ErrorEnvelope {
            code,
            kind: kind.to_owned(),
            message: message.into(),
            retryable,
            details,
        }))
    }

    pub fn invalid_op(op: &str) -> Self {
        Self::new(
            codes::INVALID_OP,
            "invalid_op",
            format!("unknown operation {op:?}"),
            false,
            None,
        )
    }

    pub fn invalid_params(message: impl Into<String>) -> Self {
        Self::new(
            codes::INVALID_PARAMS,
            "invalid_params",
            message,
            false,
            None,
        )
    }

    pub fn invalid_handle(message: impl Into<String>, details: Option<serde_json::Value>) -> Self {
        Self::new(
            codes::INVALID_HANDLE,
            "invalid_handle",
            message,
            false,
            details,
        )
    }

    pub fn mode_mismatch(op: &str, expected: &str, actual: &str) -> Self {
        Self::new(
            codes::MODE_MISMATCH,
            "mode_mismatch",
            format!("operation {op:?} has mode {expected}, cannot invoke as {actual}"),
            false,
            None,
        )
    }

    pub fn aborted() -> Self {
        Self::new(
            codes::ABORTED,
            "aborted",
            "operation cancelled via abort handle",
            false,
            None,
        )
    }

    pub fn buffer_too_small(needed: usize, capacity: usize) -> Self {
        Self::new(
            codes::BUFFER_TOO_SMALL,
            "buffer_too_small",
            format!("caller buffer capacity {capacity} is smaller than required {needed} bytes"),
            true,
            Some(serde_json::json!({ "needed": needed, "capacity": capacity })),
        )
    }

    pub fn from_channel(error: ChannelError) -> Self {
        match error {
            ChannelError::Closed { reason } => {
                Self::new(codes::CHANNEL_CLOSED, "channel_closed", reason, false, None)
            }
            ChannelError::Rejected { reason } => Self::new(
                codes::CHANNEL_REJECTED,
                "channel_rejected",
                reason,
                false,
                None,
            ),
        }
    }

    pub fn from_session(error: rutis_bridge::session::Error) -> Self {
        use rutis_bridge::session::{code, Error};
        match &error {
            Error::Remote { name, message, .. } if name == "ServiceNotFound" => Self::new(
                codes::SERVICE_NOT_FOUND,
                "service_not_found",
                message.clone(),
                false,
                None,
            ),
            Error::Remote {
                name,
                message,
                graph,
            } => Self::new(
                codes::REMOTE_THROWN,
                "remote_thrown",
                error.to_string(),
                false,
                Some(serde_json::json!({
                    "name": name,
                    "message": message,
                    "graph": graph,
                })),
            ),
            Error::Binding {
                code: Some(c),
                message,
                data,
            } => {
                let mapped = match *c {
                    code::UNAVAILABLE => codes::SERVICE_NOT_FOUND,
                    code::NO_METHOD => codes::NO_METHOD,
                    code::BAD_ARGUMENT | code::BAD_VALUE | code::BAD_RESULT => codes::BAD_ARGUMENT,
                    _ => codes::REMOTE_THROWN,
                };
                Self::new(mapped, c, message.clone(), false, data.clone())
            }
            Error::Value { message, reason } => Self::new(
                codes::BAD_ARGUMENT,
                "bad_value",
                message.clone(),
                false,
                reason.map(|r| serde_json::json!({ "reason": r })),
            ),
            Error::Handshake(h) => Self::new(
                codes::HANDSHAKE_FAILED,
                "handshake_failed",
                h.to_string(),
                false,
                None,
            ),
            Error::Transport(msg) | Error::SyncWaitCycle(msg) => {
                Self::new(codes::CHANNEL_CLOSED, "transport", msg.clone(), true, None)
            }
            Error::Binding {
                code: None,
                message,
                data,
            } => Self::new(
                codes::REMOTE_THROWN,
                "binding_error",
                message.clone(),
                false,
                data.clone(),
            ),
        }
    }
}
