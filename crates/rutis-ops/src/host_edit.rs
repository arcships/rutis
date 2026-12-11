//! Configuration loading, layer reconciliation, imperative edits, and SHM
//! channel setup helpers for [`ManagedHost`].

use std::collections::BTreeMap;
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex};
use std::time::Duration;

use rutis_bridge::Channel;
use rutis_host::config::{BunRuntime, HostConfig, NodeRuntime, PythonRuntime, Runtimes};
use rutis_host::rows_file::{RowsFile, LAYER as DEFAULT_LAYER};
use rutis_loader::edit::{Editable, NewEntry, Version};
use rutis_loader::report::Isolate;
use rutis_loader::{Layer, LoaderError, Patch};
use serde_json::{json, Value};

use crate::channel::{
    ManagedChannel, ShmAttachRequest, ShmChannelRequest, ShmCreateResponse, SingleChannelResponse,
};
use crate::dto::*;
use crate::envelope::{codes, OpsError};
use crate::handle::{Entry, HandleRegistry, Owner};
use crate::host_ops::ManagedHost;

impl ManagedHost {
    pub async fn reconcile(
        &self,
        req: HostReconcileRequest,
    ) -> Result<ReconcileReportDto, OpsError> {
        let layers = match req.layers {
            Some(explicit) => explicit
                .into_iter()
                .map(|l| {
                    let patches: Vec<Patch> = serde_json::from_value(Value::Array(l.patches))
                        .map_err(|e| {
                            OpsError::new(
                                codes::CONFIG_INVALID,
                                "invalid_layer_patches",
                                format!("layer {}: {e}", l.name),
                                false,
                                None,
                            )
                        })?;
                    Ok(Layer::new(l.name, patches))
                })
                .collect::<Result<Vec<_>, OpsError>>()?,
            None => vec![rows_to_layer(DEFAULT_LAYER, req.rows.unwrap_or_default())?],
        };
        let editable_name = req
            .editable_layer
            .unwrap_or_else(|| DEFAULT_LAYER.to_owned());
        let editable =
            layers
                .iter()
                .any(|l| l.name == editable_name)
                .then(|| match &self.rows_file {
                    Some(file) if editable_name == DEFAULT_LAYER => file.editable(),
                    _ => Editable::new(editable_name, Version::default()),
                });
        let report = self
            .loader
            .reconcile(layers, editable)
            .await
            .map_err(from_loader_reconcile)?;
        Ok(report.into())
    }

    pub async fn edit(&self, req: HostEditRequest) -> Result<HostEditResponse, OpsError> {
        match req {
            HostEditRequest::Create {
                id,
                name,
                config,
                group,
                instanced,
                disabled,
                inject,
                isolate,
                parent,
                position,
            } => {
                let entry = NewEntry {
                    id,
                    name,
                    config,
                    group,
                    instanced,
                    disabled,
                    inject,
                    isolate: parse_isolate_map(isolate)?,
                };
                let (created_id, _) = self
                    .loader
                    .create(entry, parent.as_deref(), position)
                    .await
                    .map_err(from_loader_edit)?;
                Ok(HostEditResponse {
                    id: Some(created_id),
                    report: None,
                })
            }
            HostEditRequest::Update { id, config } => {
                self.loader
                    .update(&id, config)
                    .await
                    .map_err(from_loader_edit)?;
                Ok(HostEditResponse {
                    id: Some(id),
                    report: None,
                })
            }
            HostEditRequest::SetDisabled { id, disabled } => {
                self.loader
                    .set_disabled(&id, disabled)
                    .await
                    .map_err(from_loader_edit)?;
                Ok(HostEditResponse {
                    id: Some(id),
                    report: None,
                })
            }
            HostEditRequest::SetInject { id, inject } => {
                self.loader
                    .set_inject(&id, inject)
                    .await
                    .map_err(from_loader_edit)?;
                Ok(HostEditResponse {
                    id: Some(id),
                    report: None,
                })
            }
            HostEditRequest::SetIsolate { id, isolate } => {
                self.loader
                    .set_isolate(&id, parse_isolate_map(isolate)?)
                    .await
                    .map_err(from_loader_edit)?;
                Ok(HostEditResponse {
                    id: Some(id),
                    report: None,
                })
            }
            HostEditRequest::RenameModule { id, name } => {
                self.loader
                    .rename_module(&id, &name)
                    .await
                    .map_err(from_loader_edit)?;
                Ok(HostEditResponse {
                    id: Some(id),
                    report: None,
                })
            }
            HostEditRequest::MoveTo {
                id,
                parent,
                position,
            } => {
                self.loader
                    .move_to(&id, parent.as_deref(), position)
                    .await
                    .map_err(from_loader_edit)?;
                Ok(HostEditResponse {
                    id: Some(id),
                    report: None,
                })
            }
            HostEditRequest::Remove { id, timeout_ms } => {
                match timeout_ms {
                    Some(ms) => self
                        .loader
                        .remove_with_timeout(&id, Duration::from_millis(ms))
                        .await
                        .map_err(from_loader_edit)?,
                    None => self.loader.remove(&id).await.map_err(from_loader_edit)?,
                }
                Ok(HostEditResponse {
                    id: Some(id),
                    report: None,
                })
            }
            HostEditRequest::ReloadRow { id, timeout_ms } => {
                let report = match timeout_ms {
                    Some(ms) => self
                        .loader
                        .reload_with_timeout(&id, Duration::from_millis(ms))
                        .await
                        .map_err(from_loader_edit)?,
                    None => self.loader.reload(&id).await.map_err(from_loader_edit)?,
                };
                Ok(HostEditResponse {
                    id: Some(id),
                    report: Some(report.into()),
                })
            }
        }
    }

    pub async fn reload(&self, req: HostReloadRequest) -> Result<HostReloadResponse, OpsError> {
        let cwd = std::env::current_dir().unwrap_or_else(|_| PathBuf::from("."));
        let text = serde_json::to_string(&req.config)
            .map_err(|e| OpsError::invalid_params(e.to_string()))?;
        let new_cfg = HostConfig::parse(&text, &cwd.join("rutis.json")).map_err(|msg| {
            OpsError::new(codes::CONFIG_INVALID, "config_invalid", msg, false, None)
        })?;
        let mut guard = self.host.lock().await;
        let reloaded = guard.reload(new_cfg).await.map_err(|msg| {
            OpsError::new(codes::RELOAD_REFUSED, "reload_refused", msg, false, None)
        })?;
        Ok(HostReloadResponse {
            rows: reloaded.rows,
            stopped: reloaded.stopped,
            warnings: reloaded.warnings,
        })
    }
}

fn provided_local_runtimes(req: &HostStartRequest) -> Runtimes {
    let mut provided = Runtimes::default();
    let Some(spec) = &req.local_runtime else {
        return provided;
    };
    let anchor = spec
        .anchor
        .as_deref()
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from("."));
    match spec.name.as_str() {
        "node" => {
            provided.node = Some(NodeRuntime {
                project: anchor,
                runtime: None,
                restart: Default::default(),
            });
        }
        "py" => {
            provided.py = Some(PythonRuntime {
                project: anchor,
                python: None,
                restart: Default::default(),
            });
        }
        "bun" => {
            provided.bun = Some(BunRuntime {
                project: anchor,
                runtime: None,
                program: None,
                restart: Default::default(),
            });
        }
        _ => {}
    }
    provided
}

pub(crate) fn load_host_config(
    req: &HostStartRequest,
    cwd: &Path,
) -> Result<(HostConfig, Option<Arc<RowsFile>>), OpsError> {
    let provided = provided_local_runtimes(req);
    if let Some(path_str) = &req.config_path {
        let path = PathBuf::from(path_str);
        if req.persist_edits {
            let seen = Arc::new(Mutex::new(None));
            let file = RowsFile::new(&path, seen);
            let cfg = file.read().map_err(|msg| {
                OpsError::new(codes::CONFIG_INVALID, "config_invalid", msg, false, None)
            })?;
            return Ok((cfg, Some(file)));
        }
        let cfg = HostConfig::read_beside(&path, &provided).map_err(|msg| {
            OpsError::new(codes::CONFIG_INVALID, "config_invalid", msg, false, None)
        })?;
        return Ok((cfg, None));
    }
    let val = req.config.clone().unwrap_or_else(|| json!({}));
    let text = serde_json::to_string(&val).map_err(|e| OpsError::invalid_params(e.to_string()))?;
    let cfg = HostConfig::parse_beside(&text, &cwd.join("rutis.json"), &provided)
        .map_err(|msg| OpsError::new(codes::CONFIG_INVALID, "config_invalid", msg, false, None))?;
    Ok((cfg, None))
}

pub(crate) fn make_channel_pair(
    transport: TransportKind,
    shm_ring_capacity: Option<usize>,
) -> Result<(Channel, Channel), OpsError> {
    match transport {
        TransportKind::Memory => Ok(rutis_bridge::memory::pair()),
        TransportKind::Shm => {
            #[cfg(unix)]
            {
                let cap = shm_ring_capacity.unwrap_or(rutis_bridge::pipe::shm::DEFAULT_RING_CAP);
                if !cap.is_power_of_two() || cap < 4096 {
                    return Err(OpsError::invalid_params(
                        "shmRingCapacity must be a power of two >= 4096",
                    ));
                }
                rutis_bridge::pipe::shm::pair_with_capacity(cap).map_err(|e| {
                    OpsError::new(codes::SHM_FAILED, "shm_failed", e.to_string(), false, None)
                })
            }
            #[cfg(not(unix))]
            {
                let _ = shm_ring_capacity;
                Err(OpsError::new(
                    codes::SHM_FAILED,
                    "shm_unsupported",
                    "shared-memory channels are supported on Unix targets only",
                    false,
                    None,
                ))
            }
        }
    }
}

pub(crate) fn shm_create_op(
    reg: &HandleRegistry,
    owner: Owner,
    req: ShmChannelRequest,
) -> Result<ShmCreateResponse, OpsError> {
    #[cfg(unix)]
    {
        use std::os::fd::IntoRawFd;
        let cap = req
            .ring_capacity
            .unwrap_or(rutis_bridge::pipe::shm::DEFAULT_RING_CAP);
        if !cap.is_power_of_two() || cap < 4096 {
            return Err(OpsError::invalid_params(
                "ringCapacity must be a power of two >= 4096",
            ));
        }
        let (host_ch, shm_fd, peer_send, peer_recv) =
            rutis_bridge::pipe::shm::create_cross_process(cap).map_err(|e| {
                OpsError::new(codes::SHM_FAILED, "shm_failed", e.to_string(), false, None)
            })?;
        let host_channel = reg.insert(
            owner,
            Entry::Channel(Arc::new(ManagedChannel::new(host_ch))),
        );
        Ok(ShmCreateResponse {
            host_channel,
            shm_fd: shm_fd.into_raw_fd(),
            peer_send_wake_fd: peer_send.into_raw_fd(),
            peer_recv_wake_fd: peer_recv.into_raw_fd(),
        })
    }
    #[cfg(not(unix))]
    {
        let _ = (reg, owner, req);
        Err(OpsError::new(
            codes::SHM_FAILED,
            "shm_unsupported",
            "shared-memory channels are supported on Unix targets only",
            false,
            None,
        ))
    }
}

pub(crate) fn shm_attach_op(
    reg: &HandleRegistry,
    owner: Owner,
    req: ShmAttachRequest,
) -> Result<SingleChannelResponse, OpsError> {
    #[cfg(unix)]
    {
        use std::os::fd::{FromRawFd, OwnedFd};
        use std::os::unix::net::UnixStream;
        if req.shm_fd < 0 || req.send_wake_fd < 0 || req.recv_wake_fd < 0 {
            return Err(OpsError::invalid_params(
                "file descriptors must be non-negative",
            ));
        }
        // SAFETY: caller transfers ownership of the three descriptors created by `shmCreate`.
        let (shm_owned, send_wake, recv_wake) = unsafe {
            (
                OwnedFd::from_raw_fd(req.shm_fd),
                UnixStream::from_raw_fd(req.send_wake_fd),
                UnixStream::from_raw_fd(req.recv_wake_fd),
            )
        };
        let ch = rutis_bridge::pipe::shm::attach_peer(req.shm_fd, send_wake, recv_wake).map_err(
            |e| {
                OpsError::new(
                    codes::SHM_FAILED,
                    "shm_attach_failed",
                    e.to_string(),
                    false,
                    None,
                )
            },
        )?;
        drop(shm_owned);
        let channel = reg.insert(owner, Entry::Channel(Arc::new(ManagedChannel::new(ch))));
        Ok(SingleChannelResponse { channel })
    }
    #[cfg(not(unix))]
    {
        let _ = (reg, owner, req);
        Err(OpsError::new(
            codes::SHM_FAILED,
            "shm_unsupported",
            "shared-memory channels are supported on Unix targets only",
            false,
            None,
        ))
    }
}

pub(crate) fn rows_to_layer(name: &str, rows: Vec<Value>) -> Result<Layer, OpsError> {
    let patches: Vec<Patch> = serde_json::from_value(json!([{ "insert": rows }])).map_err(|e| {
        OpsError::new(
            codes::CONFIG_INVALID,
            "invalid_rows",
            e.to_string(),
            false,
            None,
        )
    })?;
    Ok(Layer::new(name, patches))
}

fn parse_isolate_map(raw: BTreeMap<String, Value>) -> Result<BTreeMap<String, Isolate>, OpsError> {
    let mut out = BTreeMap::new();
    for (k, v) in raw {
        let iso = match v {
            Value::Bool(true) => Isolate::Private,
            Value::String(label) => Isolate::Shared(label),
            other => {
                return Err(OpsError::invalid_params(format!(
                    "isolate.{k}: expected true or string scope label, got {other}"
                )))
            }
        };
        out.insert(k, iso);
    }
    Ok(out)
}

pub(crate) fn from_loader_reconcile(err: LoaderError) -> OpsError {
    OpsError::new(
        codes::RECONCILE_FAILED,
        "reconcile_failed",
        err.to_string(),
        false,
        None,
    )
}

fn from_loader_edit(err: LoaderError) -> OpsError {
    OpsError::new(
        codes::EDIT_FAILED,
        "edit_failed",
        err.to_string(),
        false,
        None,
    )
}
