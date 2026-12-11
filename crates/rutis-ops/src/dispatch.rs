//! Zero-`Value`-tree operation dispatcher (`&str -> Req -> Future<Res> -> String`).
//!
//! Deserializes incoming JSON strings directly into typed `Req` values and
//! serializes typed `Res` values directly to `String`, avoiding intermediate
//! `serde_json::Value` allocations (`aimux` RFC-0049 D3).

use std::collections::HashMap;
use std::future::Future;
use std::pin::Pin;
use std::sync::Arc;

use schemars::JsonSchema;
use serde::de::DeserializeOwned;
use serde::Serialize;
use tokio_util::sync::CancellationToken;

use crate::channel::EmptyRequest;
use crate::dto::{HostStartRequest, HostStartResponse};
use crate::envelope::{codes, OpsError};
use crate::frame::{single_error_stream, FrameStream};
use crate::handle::{HandleId, HandleRegistry, Owner};
use crate::host_ops::{HostStartExtra, ManagedHost};
use crate::op::{OpDescriptor, OpMode, TypeRef};

pub(crate) type BoxCallFuture =
    Pin<Box<dyn Future<Output = Result<String, OpsError>> + Send + 'static>>;

pub(crate) type CallHandler =
    Box<dyn Fn(Arc<HandleRegistry>, Owner, HandleId, &str) -> BoxCallFuture + Send + Sync>;

pub(crate) type StreamHandler = Box<
    dyn Fn(&HandleRegistry, Owner, HandleId, &str, Option<CancellationToken>) -> FrameStream
        + Send
        + Sync,
>;

pub(crate) struct CallRoute {
    pub(crate) descriptor: OpDescriptor,
    pub(crate) invoke: CallHandler,
}

pub(crate) struct StreamRoute {
    pub(crate) descriptor: OpDescriptor,
    pub(crate) open: StreamHandler,
}

pub(crate) enum Route {
    Call(CallRoute),
    Stream(StreamRoute),
}

impl Route {
    fn descriptor(&self) -> OpDescriptor {
        match self {
            Self::Call(r) => r.descriptor,
            Self::Stream(r) => r.descriptor,
        }
    }
}

/// Canonical control-plane dispatcher shared by every FFI binding.
pub struct Dispatcher {
    registry: Arc<HandleRegistry>,
    ordered_names: Vec<&'static str>,
    routes: HashMap<&'static str, Route>,
}

impl Default for Dispatcher {
    fn default() -> Self {
        Self::new()
    }
}

impl Dispatcher {
    pub fn new() -> Self {
        Self::with_registry(Arc::new(HandleRegistry::new()))
    }

    pub fn with_registry(registry: Arc<HandleRegistry>) -> Self {
        let mut d = Self {
            registry,
            ordered_names: Vec::with_capacity(24),
            routes: HashMap::with_capacity(24),
        };
        d.register_builtin_ops();
        d
    }

    pub fn registry(&self) -> &Arc<HandleRegistry> {
        &self.registry
    }

    pub fn descriptors(&self) -> Vec<OpDescriptor> {
        self.ordered_names
            .iter()
            .filter_map(|name| self.routes.get(name).map(Route::descriptor))
            .collect()
    }

    /// Start a [`ManagedHost`] directly in Rust with custom [`HostStartExtra`]
    /// (such as compiled-in Rust `Builtins`).
    pub async fn start_host_with_extra(
        &self,
        owner: Owner,
        req: HostStartRequest,
        extra: HostStartExtra,
    ) -> Result<HostStartResponse, OpsError> {
        ManagedHost::start(&self.registry, owner, req, extra).await
    }

    /// Execute a unary `OpMode::Call` operation directly from a `&str` JSON
    /// request to a `String` JSON response without an intermediate `Value` tree.
    pub async fn call(
        &self,
        owner: Owner,
        handle: HandleId,
        op: &str,
        params_json: &str,
        abort: Option<HandleId>,
    ) -> Result<String, OpsError> {
        let Some(route) = self.routes.get(op) else {
            return Err(OpsError::invalid_op(op));
        };
        let call_route = match route {
            Route::Call(r) => r,
            Route::Stream(_) => return Err(OpsError::mode_mismatch(op, "stream", "call")),
        };
        let token = match abort {
            Some(abort_id) => {
                let tok = self.registry.get_abort(owner, abort_id)?;
                if tok.is_cancelled() {
                    return Err(OpsError::aborted());
                }
                Some(tok)
            }
            None => None,
        };
        let body = if params_json.trim().is_empty() {
            "{}"
        } else {
            params_json
        };
        let fut = (call_route.invoke)(self.registry.clone(), owner, handle, body);
        match token {
            None => fut.await,
            Some(tok) => tokio::select! {
                biased;
                () = tok.cancelled() => Err(OpsError::aborted()),
                res = fut => res,
            },
        }
    }

    /// Open a server-streaming `OpMode::Stream` operation.
    pub fn stream(
        &self,
        owner: Owner,
        handle: HandleId,
        op: &str,
        params_json: &str,
        abort: Option<HandleId>,
    ) -> FrameStream {
        let Some(route) = self.routes.get(op) else {
            return single_error_stream(OpsError::invalid_op(op));
        };
        let stream_route = match route {
            Route::Stream(r) => r,
            Route::Call(_) => {
                return single_error_stream(OpsError::mode_mismatch(op, "call", "stream"))
            }
        };
        let token = match abort {
            Some(abort_id) => match self.registry.get_abort(owner, abort_id) {
                Ok(tok) => Some(tok),
                Err(err) => return single_error_stream(err),
            },
            None => None,
        };
        let body = if params_json.trim().is_empty() {
            "{}"
        } else {
            params_json
        };
        (stream_route.open)(&self.registry, owner, handle, body, token)
    }

    pub(crate) fn add_call<Req, Res, F, Fut>(
        &mut self,
        name: &'static str,
        summary: &'static str,
        handle_kind: Option<&'static str>,
        req_name: &'static str,
        res_name: &'static str,
        handler: F,
    ) where
        Req: DeserializeOwned + JsonSchema + Send + 'static,
        Res: Serialize + JsonSchema + Send + 'static,
        F: Fn(Arc<HandleRegistry>, Owner, HandleId, Req) -> Fut + Send + Sync + 'static,
        Fut: Future<Output = Result<Res, OpsError>> + Send + 'static,
    {
        let descriptor = OpDescriptor {
            name,
            mode: OpMode::Call,
            summary,
            handle_kind,
            request: TypeRef::of::<Req>(req_name),
            response: TypeRef::of::<Res>(res_name),
            stream_event: None,
        };
        let handler = Arc::new(handler);
        let invoke = Box::new(
            move |reg: Arc<HandleRegistry>,
                  owner: Owner,
                  id: HandleId,
                  raw: &str|
                  -> BoxCallFuture {
                let parsed: Result<Req, _> = serde_json::from_str(raw);
                let handler = handler.clone();
                Box::pin(async move {
                    let req = parsed.map_err(|e| OpsError::invalid_params(e.to_string()))?;
                    let res = handler(reg, owner, id, req).await?;
                    serde_json::to_string(&res).map_err(|e| {
                        OpsError::new(
                            codes::INTERNAL_ERROR,
                            "serialize_failed",
                            e.to_string(),
                            false,
                            None,
                        )
                    })
                })
            },
        );
        self.ordered_names.push(name);
        self.routes
            .insert(name, Route::Call(CallRoute { descriptor, invoke }));
    }

    pub(crate) fn add_stream<Req, Ev, F>(
        &mut self,
        name: &'static str,
        summary: &'static str,
        handle_kind: Option<&'static str>,
        req_name: &'static str,
        event_name: &'static str,
        handler: F,
    ) where
        Req: DeserializeOwned + JsonSchema + Send + 'static,
        Ev: Serialize + JsonSchema + Send + 'static,
        F: Fn(&HandleRegistry, Owner, HandleId, Req, Option<CancellationToken>) -> FrameStream
            + Send
            + Sync
            + 'static,
    {
        let descriptor = OpDescriptor {
            name,
            mode: OpMode::Stream,
            summary,
            handle_kind,
            request: TypeRef::of::<Req>(req_name),
            response: TypeRef::of::<EmptyRequest>("EmptyResponse"),
            stream_event: Some(TypeRef::of::<Ev>(event_name)),
        };
        let open = Box::new(
            move |reg: &HandleRegistry,
                  owner: Owner,
                  id: HandleId,
                  raw: &str,
                  abort: Option<CancellationToken>|
                  -> FrameStream {
                let req: Req = match serde_json::from_str(raw) {
                    Ok(v) => v,
                    Err(e) => return single_error_stream(OpsError::invalid_params(e.to_string())),
                };
                handler(reg, owner, id, req, abort)
            },
        );
        self.ordered_names.push(name);
        self.routes
            .insert(name, Route::Stream(StreamRoute { descriptor, open }));
    }
}
