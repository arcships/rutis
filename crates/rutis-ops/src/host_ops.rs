//! Embedded `Host` startup, readiness, inspection, service invocation, and
//! shutdown.

use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::time::Duration;

use rutis::host::CtxHost;
use rutis::Ctx;
use rutis_bridge::session::{call_service, host_key, Dynamic, HostDispatch};
use rutis_bridge::Session;
use rutis_host::host::{Embedding, Host, RegisterBuiltins};
use rutis_host::rows_file::{RowsFile, LAYER as DEFAULT_LAYER};
use rutis_loader::edit::{Editable, Version};
use rutis_loader::Loader;
use tokio::sync::{broadcast, Mutex as AsyncMutex};
use tokio_util::sync::CancellationToken;

use crate::channel::ManagedChannel;
use crate::dto::*;
use crate::envelope::{codes, OpsError};
use crate::fast::{FastEventCallback, FastHostTable, FastServiceCallback};
use crate::frame::FrameStream;
use crate::handle::{Entry, HandleRegistry, Owner};
use crate::host_edit::{from_loader_reconcile, load_host_config, make_channel_pair, rows_to_layer};
use crate::inproc::InProcessRuntimePlugin;

/// Rust-only startup hooks for tests and native embeddings extending
/// [`ManagedHost::start`].
#[derive(Default)]
pub struct HostStartExtra {
    pub builtins: Option<RegisterBuiltins>,
}

const DEFAULT_DROP_SHUTDOWN_DEADLINE: Duration = Duration::from_secs(5);

/// Embedded `rutis_host::Host` instance managed behind a `HandleKind::Host`
/// handle.
pub struct ManagedHost {
    pub(crate) host: Arc<AsyncMutex<Host>>,
    pub(crate) root: Ctx,
    pub(crate) loader: Loader,
    pub(crate) rows_file: Option<Arc<RowsFile>>,
    errors: broadcast::Sender<String>,
    fast: FastHostTable,
    shutdown_done: AtomicBool,
}

impl std::fmt::Debug for ManagedHost {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("ManagedHost").finish_non_exhaustive()
    }
}

impl ManagedHost {
    pub async fn start(
        registry: &HandleRegistry,
        owner: Owner,
        req: HostStartRequest,
        extra: HostStartExtra,
    ) -> Result<HostStartResponse, OpsError> {
        let cwd = std::env::current_dir().unwrap_or_else(|_| PathBuf::from("."));
        let (mut config, rows_file) = load_host_config(&req, &cwd)?;
        let warnings = config.warnings.clone();

        let (err_tx, _) = broadcast::channel::<String>(256);
        let err_sink_tx = err_tx.clone();
        let observe = Arc::new(move |kind: &rutis::host::ErrorKind| {
            let _ = err_sink_tx.send(kind.to_string());
        });

        let npm_runtime = req
            .local_runtime
            .as_ref()
            .filter(|spec| spec.npm_default)
            .map(|spec| spec.name.clone());

        let embedding = Embedding {
            builtins: extra.builtins,
            rows_file: rows_file.clone(),
            observe: Some(observe),
        };

        let mut host = Host::start_with_npm_runtime(&config, embedding, npm_runtime.as_deref())
            .await
            .map_err(|msg| {
                OpsError::new(
                    codes::HOST_START_FAILED,
                    "host_start_failed",
                    msg,
                    false,
                    None,
                )
            })?;

        let mut local_channel_id = None;
        if let Some(spec) = &req.local_runtime {
            let (host_end, peer_end) = make_channel_pair(req.transport, req.shm_ring_capacity)?;
            let anchor = spec
                .anchor
                .as_deref()
                .map(PathBuf::from)
                .unwrap_or_else(|| cwd.clone());
            let plugin = InProcessRuntimePlugin::new(spec.name.clone(), anchor, host_end);
            let handle = plugin.handle();
            let fiber = host.root().plugin(plugin);
            host.attach_runtime(spec.name.clone(), handle, fiber);
            local_channel_id = Some(registry.insert(
                owner,
                Entry::Channel(Arc::new(ManagedChannel::new(peer_end))),
            ));
        }

        let initial_rows = std::mem::take(&mut config.rows);
        let initial_layer = rows_to_layer(DEFAULT_LAYER, initial_rows)?;
        let editable = Some(match &rows_file {
            Some(file) => file.editable(),
            None => Editable::new(DEFAULT_LAYER, Version::default()),
        });
        host.loader
            .reconcile(vec![initial_layer], editable)
            .await
            .map_err(from_loader_reconcile)?;

        let _ = host.supervise();
        let listening = host
            .listening
            .iter()
            .map(|(name, addr)| BoundListenerDto {
                name: name.clone(),
                address: addr.to_string(),
            })
            .collect();
        let id = host.config().id.clone();
        let root = host.root();
        let loader = host.loader.clone();

        let managed = Arc::new(Self {
            host: Arc::new(AsyncMutex::new(host)),
            root,
            loader,
            rows_file,
            errors: err_tx,
            fast: FastHostTable::new(),
            shutdown_done: AtomicBool::new(false),
        });
        let host_id = registry.insert(owner, Entry::Host(managed));

        Ok(HostStartResponse {
            host: host_id,
            local_channel: local_channel_id,
            id,
            listening,
            warnings,
        })
    }

    pub fn root(&self) -> Ctx {
        self.root.clone()
    }

    pub fn loader(&self) -> &Loader {
        &self.loader
    }

    pub async fn wait_ready(
        &self,
        req: HostWaitReadyRequest,
    ) -> Result<HostWaitReadyResponse, OpsError> {
        let wait_all = async {
            {
                let guard = self.host.lock().await;
                guard.runtimes_ready().await.map_err(|msg| {
                    OpsError::new(
                        codes::HANDSHAKE_FAILED,
                        "runtime_not_ready",
                        msg,
                        false,
                        None,
                    )
                })?;
            }
            // Mirror `Host::start_rows`: re-reconcile current layers so rows
            // released by newly-ready runtimes complete `apply` before returning.
            let layers = self.loader.layers();
            if !layers.is_empty() {
                let editable = self.loader.editable();
                self.loader
                    .reconcile(layers, editable)
                    .await
                    .map_err(from_loader_reconcile)?;
            }
            Ok::<_, OpsError>(HostWaitReadyResponse { ready: true })
        };
        match req.timeout_ms {
            Some(ms) => match tokio::time::timeout(Duration::from_millis(ms), wait_all).await {
                Ok(res) => res,
                Err(_) => Err(OpsError::new(
                    codes::HANDSHAKE_FAILED,
                    "wait_ready_timeout",
                    format!("runtimes did not become ready within {ms}ms"),
                    true,
                    None,
                )),
            },
            None => wait_all.await,
        }
    }

    pub async fn status(&self) -> Result<HostStatusDto, OpsError> {
        let guard = self.host.lock().await;
        let text = (guard.status_report())();
        Ok(project_status(self.loader.status(), text))
    }

    pub fn entries(&self, req: HostEntriesRequest) -> HostEntriesResponse {
        let entries = match req.id {
            Some(id) => self
                .loader
                .get(&id)
                .into_iter()
                .map(EntryDto::from)
                .collect(),
            None => self
                .loader
                .entries()
                .into_iter()
                .map(EntryDto::from)
                .collect(),
        };
        HostEntriesResponse { entries }
    }

    pub async fn diagnostics(
        &self,
        req: HostDiagnosticsRequest,
    ) -> Result<HostDiagnosticsResponse, OpsError> {
        let guard = self.host.lock().await;
        let diag = self.root.diagnostics();
        let deps = guard.row_dependencies();
        let obs = req
            .include_observability
            .then(|| guard.observability_snapshot());
        let sites = req.include_sites.then(|| guard.observability_sites());
        Ok(project_diagnostics(diag, deps, obs, sites))
    }

    pub async fn check(&self, req: HostCheckRequest) -> Result<CheckReportDto, OpsError> {
        let guard = self.host.lock().await;
        let report = guard.check(req.rows).await.map_err(|msg| {
            OpsError::new(codes::CONFIG_INVALID, "check_failed", msg, false, None)
        })?;
        Ok(project_check(report))
    }

    pub fn open_channel(
        &self,
        registry: &HandleRegistry,
        owner: Owner,
        req: HostOpenChannelRequest,
    ) -> Result<crate::channel::SingleChannelResponse, OpsError> {
        let (host_end, peer_end) = make_channel_pair(req.transport, req.shm_ring_capacity)?;
        let _enter = self.root.handle().enter();
        let _ = self.root.plugin(Session::new(host_end));
        let channel = registry.insert(
            owner,
            Entry::Channel(Arc::new(ManagedChannel::new(peer_end))),
        );
        Ok(crate::channel::SingleChannelResponse { channel })
    }

    pub async fn call(&self, req: HostCallRequest) -> Result<HostCallResponse, OpsError> {
        if self
            .root
            .get_at::<dyn HostDispatch>(&host_key(&req.service))
            .is_none()
        {
            return Err(OpsError::new(
                codes::SERVICE_NOT_FOUND,
                "service_not_found",
                format!("no service named {:?} is provided", req.service),
                false,
                None,
            ));
        }
        let Dynamic(value) =
            call_service::<Dynamic>(&self.root, &req.service, &req.method, req.args)
                .await
                .map_err(OpsError::from_session)?;
        let result = value.json().map_err(OpsError::from_session)?;
        Ok(HostCallResponse { result })
    }

    pub fn watch(&self, req: HostWatchRequest, abort: Option<CancellationToken>) -> FrameStream {
        crate::watch::watch_host(self.root.clone(), &self.errors, req, abort)
    }

    pub async fn shutdown(
        &self,
        req: HostShutdownRequest,
    ) -> Result<HostShutdownResponse, OpsError> {
        let deadline = Duration::from_millis(req.deadline_ms.unwrap_or(10_000));
        let guard = self.host.lock().await;
        let mut unfinished = None;
        if let Err(why) = guard.shut_down(deadline).await {
            unfinished = Some(why.to_string());
            if req.kill_processes {
                guard.kill_own_processes().await;
            }
        } else if let Err(why) = guard
            .own_processes_exit(rutis_host::host::PROCESS_EXIT)
            .await
        {
            unfinished = Some(why.to_string());
            if req.kill_processes {
                guard.kill_own_processes().await;
            }
        }
        if unfinished.is_none() || req.kill_processes {
            self.shutdown_done.store(true, Ordering::Release);
        }
        let (still_running, waiting) = guard.still_running();
        Ok(HostShutdownResponse {
            clean: unfinished.is_none(),
            unfinished,
            still_running,
            waiting,
        })
    }

    pub fn is_shut_down(&self) -> bool {
        self.shutdown_done.load(Ordering::Acquire)
    }

    /// Idempotently shut down this host and terminate its runtime processes
    /// before its handle is released.
    pub async fn shutdown_for_drop(&self) {
        if self.shutdown_done.load(Ordering::Acquire) {
            return;
        }
        let guard = self.host.lock().await;
        if self.shutdown_done.load(Ordering::Acquire) {
            return;
        }
        shutdown_and_reap(&guard).await;
        self.shutdown_done.store(true, Ordering::Release);
    }

    pub fn on_sync_fast(&self, event: &str, cb: FastEventCallback) -> Result<u64, OpsError> {
        self.fast.on_sync(&self.root, event, cb)
    }

    pub fn off_fast(&self, listener_id: u64) -> Result<bool, OpsError> {
        self.fast.off(&self.root, listener_id)
    }

    pub fn bail_fast(&self, event: &str, payload: &[u8]) -> Result<Option<Vec<u8>>, OpsError> {
        self.fast.bail(&self.root, event, payload)
    }

    pub fn emit_fast(&self, event: &str, payload: &[u8]) -> Result<(), OpsError> {
        self.fast.emit(&self.root, event, payload)
    }

    pub fn register_fast_service(
        &self,
        name: &str,
        methods: Option<Vec<String>>,
        cb: FastServiceCallback,
    ) -> Result<(), OpsError> {
        self.fast.register_service(&self.root, name, methods, cb)
    }

    pub fn unregister_fast_service(&self, name: &str) -> Result<bool, OpsError> {
        self.fast.unregister_service(&self.root, name)
    }

    pub fn call_fast_service(
        &self,
        name: &str,
        method: &str,
        payload: &[u8],
    ) -> Result<Vec<u8>, OpsError> {
        self.fast.call_service(&self.root, name, method, payload)
    }
}

async fn shutdown_and_reap(host: &Host) {
    let clean = host.shut_down(DEFAULT_DROP_SHUTDOWN_DEADLINE).await.is_ok()
        && host
            .own_processes_exit(rutis_host::host::PROCESS_EXIT)
            .await
            .is_ok();
    if !clean {
        host.kill_own_processes().await;
    }
}

impl Drop for ManagedHost {
    fn drop(&mut self) {
        if self.shutdown_done.swap(true, Ordering::AcqRel) {
            return;
        }
        let host = self.host.clone();
        let rt = self.root.handle().clone();
        let fut = async move {
            let guard = host.lock().await;
            shutdown_and_reap(&guard).await;
        };
        match tokio::runtime::Handle::try_current() {
            Err(_) => rt.block_on(fut),
            Ok(_) if rt.runtime_flavor() == tokio::runtime::RuntimeFlavor::CurrentThread => {
                rt.spawn(fut);
            }
            Ok(_) => {
                std::thread::scope(|scope| {
                    let _ = scope.spawn(|| rt.block_on(fut)).join();
                });
            }
        }
    }
}
