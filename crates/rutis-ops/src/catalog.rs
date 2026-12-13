//! Built-in operation catalog registered into [`Dispatcher`].

use std::sync::Arc;

use rutis_bridge::Close;
use tokio_util::sync::CancellationToken;

use crate::channel::*;
use crate::dispatch::Dispatcher;
use crate::dto::*;
use crate::envelope::OpsError;
use crate::frame::single_error_stream;
use crate::handle::Entry;
use crate::host_edit::{make_channel_pair, shm_attach_op, shm_create_op};
use crate::host_ops::{HostStartExtra, ManagedHost};
use crate::manifest::manifest_digest;
use crate::op::{ABI_VERSION, OPS_VERSION};

impl Dispatcher {
    pub(crate) fn register_builtin_ops(&mut self) {
        self.add_call::<EmptyRequest, PingResponse, _, _>(
            "system.ping",
            "Return ABI version, ops version, and canonical manifest SHA-256 digest.",
            None,
            "EmptyRequest",
            "PingResponse",
            |_, _, _, _| async move {
                Ok(PingResponse {
                    abi_version: ABI_VERSION,
                    ops_version: OPS_VERSION.to_owned(),
                    manifest_digest: manifest_digest(),
                })
            },
        );

        self.add_call::<EmptyRequest, AbortCreateResponse, _, _>(
            "abort.create",
            "Create a cancellation token handle for aborting calls or streams.",
            None,
            "EmptyRequest",
            "AbortCreateResponse",
            |reg, owner, _, _| async move {
                let abort = reg.insert(owner, Entry::Abort(CancellationToken::new()));
                Ok(AbortCreateResponse { abort })
            },
        );

        self.add_call::<EmptyRequest, AbortCancelResponse, _, _>(
            "abort.cancel",
            "Trigger cancellation on an Abort handle.",
            Some("Abort"),
            "EmptyRequest",
            "AbortCancelResponse",
            |reg, owner, id, _| async move {
                let tok = reg.get_abort(owner, id)?;
                tok.cancel();
                Ok(AbortCancelResponse { cancelled: true })
            },
        );

        self.add_call::<HandleDropRequest, HandleDropResponse, _, _>(
            "handle.drop",
            "Idempotently release an owned handle.",
            None,
            "HandleDropRequest",
            "HandleDropResponse",
            |reg, owner, _, req| async move {
                let dropped = reg.drop_handle(owner, req.target);
                drop(dropped);
                Ok(HandleDropResponse { dropped: true })
            },
        );

        self.add_call::<EmptyRequest, ChannelPairResponse, _, _>(
            "channel.memoryPair",
            "Create an in-process full-duplex memory channel pair.",
            None,
            "EmptyRequest",
            "ChannelPairResponse",
            |reg, owner, _, _| async move {
                let (a, b) = rutis_bridge::memory::pair();
                let left = reg.insert(owner, Entry::Channel(Arc::new(ManagedChannel::new(a))));
                let right = reg.insert(owner, Entry::Channel(Arc::new(ManagedChannel::new(b))));
                Ok(ChannelPairResponse { left, right })
            },
        );

        self.add_call::<ShmChannelRequest, ChannelPairResponse, _, _>(
            "channel.shmPair",
            "Create a paired POSIX shared-memory SPSC ring channel (`shm-v1`).",
            None,
            "ShmChannelRequest",
            "ChannelPairResponse",
            |reg, owner, _, req| async move {
                let (a, b) = make_channel_pair(TransportKind::Shm, req.ring_capacity)?;
                let left = reg.insert(owner, Entry::Channel(Arc::new(ManagedChannel::new(a))));
                let right = reg.insert(owner, Entry::Channel(Arc::new(ManagedChannel::new(b))));
                Ok(ChannelPairResponse { left, right })
            },
        );

        self.add_call::<ShmChannelRequest, ShmCreateResponse, _, _>(
            "channel.shmCreate",
            "Create the host endpoint and peer file descriptors for a cross-process SHM channel.",
            None,
            "ShmChannelRequest",
            "ShmCreateResponse",
            |reg, owner, _, req| async move { shm_create_op(&reg, owner, req) },
        );

        self.add_call::<ShmAttachRequest, SingleChannelResponse, _, _>(
            "channel.shmAttach",
            "Attach a peer channel endpoint from shared-memory and wakeup socket file descriptors.",
            None,
            "ShmAttachRequest",
            "SingleChannelResponse",
            |reg, owner, _, req| async move { shm_attach_op(&reg, owner, req) },
        );

        self.add_call::<ChannelCloseRequest, ChannelCloseResponse, _, _>(
            "channel.close",
            "Close a channel endpoint with `done`, `replaced`, or `rejected` reason.",
            Some("Channel"),
            "ChannelCloseRequest",
            "ChannelCloseResponse",
            |reg, owner, id, req| async move {
                let ch = reg.get_channel(owner, id)?;
                let close = match req.kind.as_deref().unwrap_or("done") {
                    "done" => Close::Done,
                    "replaced" => Close::Replaced,
                    "rejected" => Close::Rejected(req.reason.unwrap_or_default()),
                    other => {
                        return Err(OpsError::invalid_params(format!(
                            "unknown close kind {other:?}, expected done, replaced, or rejected"
                        )))
                    }
                };
                ch.close(close);
                Ok(ChannelCloseResponse { closed: true })
            },
        );

        self.add_call::<HostStartRequest, HostStartResponse, _, _>(
            "host.start",
            "Start an embedded rutis Host and optional in-process language runtime channel.",
            None,
            "HostStartRequest",
            "HostStartResponse",
            |reg, owner, _, req| async move {
                ManagedHost::start(&reg, owner, req, HostStartExtra::default()).await
            },
        );

        self.add_call::<HostWaitReadyRequest, HostWaitReadyResponse, _, _>(
            "host.waitReady",
            "Wait until every configured and in-process runtime has greeted and released its rows.",
            Some("Host"),
            "HostWaitReadyRequest",
            "HostWaitReadyResponse",
            |reg, owner, id, req| async move { reg.get_host(owner, id)?.wait_ready(req).await },
        );

        self.add_call::<HostReconcileRequest, ReconcileReportDto, _, _>(
            "host.reconcile",
            "Reconcile desired row layers on a running Host.",
            Some("Host"),
            "HostReconcileRequest",
            "ReconcileReportDto",
            |reg, owner, id, req| async move { reg.get_host(owner, id)?.reconcile(req).await },
        );

        self.add_call::<HostEditRequest, HostEditResponse, _, _>(
            "host.edit",
            "Apply an imperative row edit (`create`, `update`, `set_disabled`, `remove`, `reload_row`, etc.).",
            Some("Host"),
            "HostEditRequest",
            "HostEditResponse",
            |reg, owner, id, req| async move { reg.get_host(owner, id)?.edit(req).await },
        );

        self.add_call::<HostReloadRequest, HostReloadResponse, _, _>(
            "host.reload",
            "Atomically validate and reload a full HostConfig with rollback on new failures.",
            Some("Host"),
            "HostReloadRequest",
            "HostReloadResponse",
            |reg, owner, id, req| async move { reg.get_host(owner, id)?.reload(req).await },
        );

        self.add_call::<EmptyRequest, HostStatusDto, _, _>(
            "host.status",
            "Return structured and formatted status of rows, services, runtimes, and in-flight calls.",
            Some("Host"),
            "EmptyRequest",
            "HostStatusDto",
            |reg, owner, id, _| async move { reg.get_host(owner, id)?.status().await },
        );

        self.add_call::<HostEntriesRequest, HostEntriesResponse, _, _>(
            "host.entries",
            "Inspect composed loader entries, schemas, metadata, and validation states.",
            Some("Host"),
            "HostEntriesRequest",
            "HostEntriesResponse",
            |reg, owner, id, req| async move { Ok(reg.get_host(owner, id)?.entries(req)) },
        );

        self.add_call::<HostDiagnosticsRequest, HostDiagnosticsResponse, _, _>(
            "host.diagnostics",
            "Collect kernel fiber/service diagnostics, row dependency graph, and observability summary.",
            Some("Host"),
            "HostDiagnosticsRequest",
            "HostDiagnosticsResponse",
            |reg, owner, id, req| async move { reg.get_host(owner, id)?.diagnostics(req).await },
        );

        self.add_call::<HostCheckRequest, CheckReportDto, _, _>(
            "host.check",
            "Dry-run validate rows, dependencies, cycles, and service clashes without starting plugins.",
            Some("Host"),
            "HostCheckRequest",
            "CheckReportDto",
            |reg, owner, id, req| async move { reg.get_host(owner, id)?.check(req).await },
        );

        self.add_call::<HostOpenChannelRequest, SingleChannelResponse, _, _>(
            "host.openChannel",
            "Open a new in-process or shared-memory Session channel directly into this Host.",
            Some("Host"),
            "HostOpenChannelRequest",
            "SingleChannelResponse",
            |reg, owner, id, req| async move {
                reg.get_host(owner, id)?.open_channel(&reg, owner, req)
            },
        );

        self.add_call::<HostCallRequest, HostCallResponse, _, _>(
            "host.call",
            "Invoke a method on any service provided to the Host (`#[rutis::service]`, row, peer, or fast FFI).",
            Some("Host"),
            "HostCallRequest",
            "HostCallResponse",
            |reg, owner, id, req| async move { reg.get_host(owner, id)?.call(req).await },
        );

        self.add_stream::<HostWatchRequest, HostWatchEventDto, _>(
            "host.watch",
            "Stream live loader, service, fiber, and kernel error events from a running Host.",
            Some("Host"),
            "HostWatchRequest",
            "HostWatchEventDto",
            |reg, owner, id, req, abort| match reg.get_host(owner, id) {
                Ok(host) => host.watch(req, abort),
                Err(err) => single_error_stream(err),
            },
        );

        self.add_call::<HostShutdownRequest, HostShutdownResponse, _, _>(
            "host.shutdown",
            "Gracefully unload all rows and runtimes on the Host within a bounded deadline.",
            Some("Host"),
            "HostShutdownRequest",
            "HostShutdownResponse",
            |reg, owner, id, req| async move { reg.get_host(owner, id)?.shutdown(req).await },
        );
    }
}
