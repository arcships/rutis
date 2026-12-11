//! Schema-annotated request and response contracts for `rutis-ops`.

use std::collections::BTreeMap;

use rutis_loader::report::ReconcileReport;
use schemars::JsonSchema;
use serde::{Deserialize, Serialize};
use serde_json::Value;

use crate::handle::HandleId;
pub use crate::projections::*;

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "camelCase")]
pub struct PingResponse {
    pub abi_version: u32,
    pub ops_version: String,
    pub manifest_digest: String,
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "camelCase")]
pub struct AbortCreateResponse {
    pub abort: HandleId,
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "camelCase")]
pub struct AbortCancelResponse {
    pub cancelled: bool,
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
pub struct HandleDropRequest {
    pub target: HandleId,
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "camelCase")]
pub struct HandleDropResponse {
    pub dropped: bool,
}

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "lowercase")]
pub enum TransportKind {
    #[default]
    Memory,
    Shm,
}

#[derive(Debug, Clone, Serialize, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
pub struct LocalRuntimeSpec {
    /// Row name of the embedded language runtime (e.g. `"node"`, `"py"`, `"go"`, `"swift"`, `"kotlin"`).
    pub name: String,
    /// Project directory anchor used for status and error reporting.
    pub anchor: Option<String>,
    /// Route unprefixed npm/module names to this embedded runtime.
    #[serde(default)]
    pub npm_default: bool,
}

#[derive(Debug, Default, Serialize, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
pub struct HostStartRequest {
    /// Inline `rutis.json` configuration object.
    pub config: Option<Value>,
    /// Path to a `rutis.json` file on disk.
    pub config_path: Option<String>,
    /// Optional in-process language runtime mounted on a paired channel.
    pub local_runtime: Option<LocalRuntimeSpec>,
    /// Transport used for `local_runtime` (`"memory"` default, or `"shm"`).
    #[serde(default)]
    pub transport: TransportKind,
    /// Optional power-of-two per-direction ring size when `transport == "shm"`.
    pub shm_ring_capacity: Option<usize>,
    /// Persist imperative `host.edit` mutations back to `config_path` when true.
    #[serde(default)]
    pub persist_edits: bool,
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "camelCase")]
pub struct BoundListenerDto {
    pub name: String,
    pub address: String,
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "camelCase")]
pub struct HostStartResponse {
    pub host: HandleId,
    pub local_channel: Option<HandleId>,
    pub id: String,
    pub listening: Vec<BoundListenerDto>,
    pub warnings: Vec<String>,
}

#[derive(Debug, Default, Serialize, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
pub struct HostWaitReadyRequest {
    pub timeout_ms: Option<u64>,
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "camelCase")]
pub struct HostWaitReadyResponse {
    pub ready: bool,
}

#[derive(Debug, Clone, Serialize, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
pub struct LayerDto {
    pub name: String,
    pub patches: Vec<Value>,
}

#[derive(Debug, Default, Serialize, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
pub struct HostReconcileRequest {
    /// Shorthand single-layer row list (`rutis.json` layer).
    pub rows: Option<Vec<Value>>,
    /// Explicit multi-layer patch stack (`layers` overrides `rows` when set).
    pub layers: Option<Vec<LayerDto>>,
    /// Name of the editable layer (`"rutis.json"` by default for `rows`).
    pub editable_layer: Option<String>,
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "camelCase")]
pub struct FailureDto {
    pub id: String,
    pub error: String,
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "camelCase")]
pub struct ReconcileReportDto {
    pub warnings: Vec<String>,
    pub issues: Vec<String>,
    pub new_failures: Vec<FailureDto>,
    pub failures: Vec<FailureDto>,
}

impl From<ReconcileReport> for ReconcileReportDto {
    fn from(r: ReconcileReport) -> Self {
        Self {
            warnings: r
                .warnings
                .into_iter()
                .map(|w| format!("{}[{}]: {}", w.layer, w.index, w.message))
                .collect(),
            issues: r.issues,
            new_failures: r
                .new_failures
                .into_iter()
                .map(|f| FailureDto {
                    id: f.id,
                    error: f.error,
                })
                .collect(),
            failures: r
                .failures
                .into_iter()
                .map(|f| FailureDto {
                    id: f.id,
                    error: f.error,
                })
                .collect(),
        }
    }
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(tag = "action", rename_all = "snake_case")]
pub enum HostEditRequest {
    Create {
        id: Option<String>,
        name: String,
        #[serde(default)]
        config: Value,
        #[serde(default)]
        group: bool,
        #[serde(default)]
        instanced: bool,
        #[serde(default)]
        disabled: bool,
        #[serde(default)]
        inject: Vec<String>,
        #[serde(default)]
        isolate: BTreeMap<String, Value>,
        parent: Option<String>,
        position: Option<usize>,
    },
    Update {
        id: String,
        config: Value,
    },
    SetDisabled {
        id: String,
        disabled: bool,
    },
    SetInject {
        id: String,
        inject: Vec<String>,
    },
    SetIsolate {
        id: String,
        isolate: BTreeMap<String, Value>,
    },
    RenameModule {
        id: String,
        name: String,
    },
    MoveTo {
        id: String,
        parent: Option<String>,
        position: Option<usize>,
    },
    Remove {
        id: String,
        timeout_ms: Option<u64>,
    },
    ReloadRow {
        id: String,
        timeout_ms: Option<u64>,
    },
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "camelCase")]
pub struct HostEditResponse {
    pub id: Option<String>,
    pub report: Option<ReconcileReportDto>,
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
pub struct HostReloadRequest {
    pub config: Value,
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "camelCase")]
pub struct HostReloadResponse {
    pub rows: usize,
    pub stopped: Vec<String>,
    pub warnings: Vec<String>,
}

#[derive(Debug, Default, Serialize, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
pub struct HostOpenChannelRequest {
    #[serde(default)]
    pub transport: TransportKind,
    pub shm_ring_capacity: Option<usize>,
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
pub struct HostCallRequest {
    pub service: String,
    pub method: String,
    #[serde(default)]
    pub args: Vec<Value>,
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "camelCase")]
pub struct HostCallResponse {
    pub result: Value,
}

#[derive(Debug, Default, Serialize, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
pub struct HostWatchRequest {
    #[serde(default = "default_true")]
    pub loader: bool,
    #[serde(default)]
    pub services: bool,
    #[serde(default)]
    pub fibers: bool,
    #[serde(default = "default_true")]
    pub errors: bool,
}

const fn default_true() -> bool {
    true
}

#[derive(Debug, Clone, Serialize, Deserialize, JsonSchema)]
#[serde(tag = "kind", rename_all = "snake_case")]
pub enum HostWatchEventDto {
    LoaderChanged {
        detail: Value,
    },
    ServiceChanged {
        key: String,
        change: String,
    },
    FiberStatus {
        plugin_id: u64,
        from: String,
        to: String,
    },
    KernelError {
        message: String,
    },
}

#[derive(Debug, Default, Serialize, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
pub struct HostShutdownRequest {
    pub deadline_ms: Option<u64>,
    #[serde(default)]
    pub kill_processes: bool,
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "camelCase")]
pub struct HostShutdownResponse {
    pub clean: bool,
    pub unfinished: Option<String>,
    pub still_running: Vec<String>,
    pub waiting: usize,
}
