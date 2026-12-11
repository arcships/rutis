//! Operation metadata and JSON Schema type references.

use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

/// C ABI and wire contract version exported by `rutis-ops` and `rutis-ffi`.
pub const ABI_VERSION: u32 = 1;

/// Semantic version of the `rutis-ops` operation catalog.
pub const OPS_VERSION: &str = "1.0.0";

/// Execution mode of an operation.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "snake_case")]
pub enum OpMode {
    /// Request/response unary operation returning one JSON payload.
    Call,
    /// Server-streaming operation emitting zero or more `event` frames followed
    /// by exactly one terminal `end` frame.
    Stream,
}

/// Named JSON Schema generator for an operation's request, response, or stream
/// event payload.
#[derive(Clone, Copy)]
pub struct TypeRef {
    pub name: &'static str,
    pub schema: fn() -> schemars::Schema,
}

impl TypeRef {
    pub fn of<T: JsonSchema>(name: &'static str) -> Self {
        Self {
            name,
            schema: || schemars::schema_for!(T),
        }
    }
}

impl std::fmt::Debug for TypeRef {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("TypeRef").field("name", &self.name).finish()
    }
}

/// Static descriptor of one registered operation in [`crate::dispatch::Dispatcher`].
#[derive(Debug, Clone, Copy)]
pub struct OpDescriptor {
    pub name: &'static str,
    pub mode: OpMode,
    pub summary: &'static str,
    /// Expected target handle kind (`Some("Host")`, `Some("Channel")`,
    /// `Some("Abort")`), or `None` for global ops invoked on `HandleId(0)`.
    pub handle_kind: Option<&'static str>,
    pub request: TypeRef,
    pub response: TypeRef,
    pub stream_event: Option<TypeRef>,
}
