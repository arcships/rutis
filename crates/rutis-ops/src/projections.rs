//! Read-only `JsonSchema` projections of `rutis` kernel diagnostics,
//! observability snapshots, and `rutis-loader` status/check reports.

use std::collections::{BTreeMap, BTreeSet};

use rutis::host::diagnostics::RuntimeDiagnostics;
use rutis::host::observability::{InstrumentMode, ObservabilitySnapshot, SiteRecord};
use rutis::host::FiberState;
use rutis_loader::report::{CheckReport, EntryInfo, EntryStatus, RowStatus};
use rutis_loader::status::{RuntimeState as StatusRuntimeState, Status};
use schemars::JsonSchema;
use serde::{Deserialize, Serialize};
use serde_json::Value;

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "camelCase")]
pub struct StatusRowDto {
    pub id: String,
    pub instance: Option<String>,
    pub state: String,
    pub reason: Option<String>,
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "camelCase")]
pub struct StatusServiceDto {
    pub name: String,
    pub provider: Option<String>,
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "camelCase")]
pub struct StatusRuntimeDto {
    pub name: String,
    pub state: String,
    pub reason: Option<String>,
    pub pid: Option<u32>,
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "camelCase")]
pub struct StatusCallDto {
    pub from: Option<String>,
    pub to: Option<String>,
    pub service: String,
    pub method: String,
    pub elapsed_ms: u64,
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "camelCase")]
pub struct HostStatusDto {
    pub text: String,
    pub rows: Vec<StatusRowDto>,
    pub services: Vec<StatusServiceDto>,
    pub runtimes: Vec<StatusRuntimeDto>,
    pub calls: Vec<StatusCallDto>,
}

pub fn project_status(status: Status, text: String) -> HostStatusDto {
    HostStatusDto {
        text,
        rows: status
            .rows
            .into_iter()
            .map(|r| StatusRowDto {
                id: r.id,
                instance: r.instance,
                state: entry_status_label(&r.state).to_owned(),
                reason: r.reason,
            })
            .collect(),
        services: status
            .services
            .into_iter()
            .map(|s| StatusServiceDto {
                name: s.name,
                provider: s.provider,
            })
            .collect(),
        runtimes: status
            .runtimes
            .into_iter()
            .map(|rt| StatusRuntimeDto {
                name: rt.name,
                state: match rt.state {
                    StatusRuntimeState::Running => "running",
                    StatusRuntimeState::Starting => "starting",
                    StatusRuntimeState::Down => "down",
                    StatusRuntimeState::Stopped => "stopped",
                    _ => "unknown",
                }
                .to_owned(),
                reason: rt.reason,
                pid: rt.pid,
            })
            .collect(),
        calls: status
            .calls
            .into_iter()
            .map(|c| StatusCallDto {
                from: c.from,
                to: c.to,
                service: c.service,
                method: c.method,
                elapsed_ms: c.elapsed.as_millis() as u64,
            })
            .collect(),
    }
}

pub fn entry_status_label(status: &EntryStatus) -> &'static str {
    match status {
        EntryStatus::Disabled => "disabled",
        EntryStatus::Inactive => "inactive",
        EntryStatus::Unresolved(_) => "unresolved",
        EntryStatus::Stopped => "stopped",
        EntryStatus::Running(snap) => fiber_state_label(snap.state),
        _ => "unknown",
    }
}

pub fn fiber_state_label(state: FiberState) -> &'static str {
    match state {
        FiberState::Pending => "pending",
        FiberState::Loading => "loading",
        FiberState::Active => "active",
        FiberState::Unloading => "unloading",
        FiberState::Failed => "failed",
        FiberState::Disposed => "disposed",
    }
}

#[derive(Debug, Default, Serialize, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
pub struct HostEntriesRequest {
    pub id: Option<String>,
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "camelCase")]
pub struct EntryDto {
    pub id: String,
    pub parent: Option<String>,
    pub status: String,
    pub error: Option<String>,
    pub rejected: Option<String>,
    pub options: Value,
    pub schema: Option<Value>,
    pub meta: Value,
}

impl From<EntryInfo> for EntryDto {
    fn from(e: EntryInfo) -> Self {
        let error = match &e.status {
            EntryStatus::Unresolved(err) => Some(err.to_string()),
            EntryStatus::Running(snap) => snap.error.as_ref().map(|err| err.to_string()),
            _ => None,
        };
        Self {
            id: e.id,
            parent: e.parent,
            status: entry_status_label(&e.status).to_owned(),
            error,
            rejected: e.rejected.map(|r| r.to_string()),
            options: e.options,
            schema: e.schema,
            meta: e.meta,
        }
    }
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "camelCase")]
pub struct HostEntriesResponse {
    pub entries: Vec<EntryDto>,
}

#[derive(Debug, Default, Serialize, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
pub struct HostDiagnosticsRequest {
    #[serde(default)]
    pub include_observability: bool,
    #[serde(default)]
    pub include_sites: bool,
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "camelCase")]
pub struct ObservabilitySummaryDto {
    pub mode: String,
    pub metrics_count: usize,
    pub samples_count: usize,
    pub sites_count: usize,
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "camelCase")]
pub struct HostDiagnosticsResponse {
    pub shutting_down: bool,
    pub text: String,
    pub plugin_count: usize,
    pub binding_count: usize,
    pub backlog_count: usize,
    pub row_dependencies: BTreeMap<String, Vec<String>>,
    pub observability: Option<ObservabilitySummaryDto>,
}

pub fn project_diagnostics(
    diag: RuntimeDiagnostics,
    deps: BTreeMap<String, BTreeSet<String>>,
    obs: Option<ObservabilitySnapshot>,
    sites: Option<Vec<SiteRecord>>,
) -> HostDiagnosticsResponse {
    let text = format!("{diag}");
    HostDiagnosticsResponse {
        shutting_down: diag.shutting_down,
        text,
        plugin_count: diag.plugins.len(),
        binding_count: diag.bindings.len(),
        backlog_count: diag.event_backlogs.len(),
        row_dependencies: deps
            .into_iter()
            .map(|(k, v)| (k, v.into_iter().collect()))
            .collect(),
        observability: obs.map(|snap| ObservabilitySummaryDto {
            mode: match snap.mode {
                InstrumentMode::Off => "off",
                InstrumentMode::Metrics => "metrics",
                InstrumentMode::Sampled => "sampled",
                _ => "unknown",
            }
            .to_owned(),
            metrics_count: snap.rows.len(),
            samples_count: snap.samples.len(),
            sites_count: sites.as_ref().map_or(0, Vec::len),
        }),
    }
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
pub struct HostCheckRequest {
    pub rows: Vec<Value>,
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "camelCase")]
pub struct RowCheckDto {
    pub id: String,
    pub name: String,
    pub status: String,
    pub error: Option<String>,
    pub warnings: Vec<String>,
}

#[derive(Debug, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "camelCase")]
pub struct CheckReportDto {
    pub ok: bool,
    pub rows: Vec<RowCheckDto>,
    pub issues: Vec<String>,
}

pub fn project_check(report: CheckReport) -> CheckReportDto {
    let ok = report.failing().next().is_none()
        && report.issues.is_empty()
        && report.cycles.is_empty()
        && report.clashes.is_empty();
    CheckReportDto {
        ok,
        issues: report.issues,
        rows: report
            .rows
            .into_iter()
            .map(|r| {
                let (status, error) = match r.status {
                    RowStatus::Disabled => ("disabled".to_owned(), None),
                    RowStatus::Failed(err) => ("failed".to_owned(), Some(err.to_string())),
                    RowStatus::Checked { .. } => ("checked".to_owned(), None),
                    _ => ("unknown".to_owned(), None),
                };
                RowCheckDto {
                    id: r.id,
                    name: r.name,
                    status,
                    error,
                    warnings: r.config_warnings.into_iter().map(|w| w.message).collect(),
                }
            })
            .collect(),
    }
}
