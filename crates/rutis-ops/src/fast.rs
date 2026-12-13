//! In-process native fast paths for `EventBus` and `HostDispatch` backed
//! directly by a [`ManagedHost`](crate::host_ops::ManagedHost)'s `Ctx`.
//!
//! Eliminates parallel FFI service/event side-tables: every fast service is
//! registered at `Ctx::provide_at(host_key(name), ...)` so `Loader` `inject`,
//! `host.status`, `host.call`, Rust `call_service`, and remote `Session` peers
//! share one canonical service registry while in-process C/FFI callers invoke
//! the underlying callback directly without JSON serialization.

use std::any::Any;
use std::collections::HashMap;
use std::future::Future;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{mpsc, Arc, Mutex};
use std::task::{Context, Poll, Waker};

use rutis::events::SyncCall;
use rutis::host::CtxHost;
use rutis::internal::CtxInternal;
use rutis::{Ctx, Disposer};
use rutis_bridge::events::{ArgValue, Args};
use rutis_bridge::session::{
    host_key, Error as SessionError, HostDispatch, Reply, Value as RpcValue,
};
use serde_json::Value as Json;

use crate::envelope::{codes, OpsError};

pub type FastEventCallback =
    Arc<dyn Fn(&[u8]) -> Result<Option<Vec<u8>>, String> + Send + Sync + 'static>;

pub type FastServiceCallback =
    Arc<dyn Fn(&str, &[u8]) -> Result<Vec<u8>, String> + Send + Sync + 'static>;

/// Native FFI service registered directly in `rutis` under `host_key(name)`.
pub struct FastHostService {
    name: String,
    methods: Option<Json>,
    callback: FastServiceCallback,
}

impl FastHostService {
    pub fn new(
        name: impl Into<String>,
        methods: Option<Vec<String>>,
        callback: FastServiceCallback,
    ) -> Self {
        let methods_json = methods.map(|list| {
            let mut map = serde_json::Map::with_capacity(list.len());
            for m in list {
                map.insert(m, Json::String("sync".into()));
            }
            Json::Object(map)
        });
        Self {
            name: name.into(),
            methods: methods_json,
            callback,
        }
    }

    #[inline]
    pub fn call_direct(&self, method: &str, payload: &[u8]) -> Result<Vec<u8>, OpsError> {
        (self.callback)(method, payload).map_err(|msg| {
            OpsError::new(
                codes::REMOTE_THROWN,
                "fast_service_error",
                format!("{}.{method}: {msg}", self.name),
                false,
                None,
            )
        })
    }
}

impl HostDispatch for FastHostService {
    fn invoke(&self, method: &str, args: RpcValue) -> Reply {
        let list = args.list()?;
        let mut binary_arg = false;
        let payload: Vec<u8> = match list.as_slice() {
            [] => Vec::new(),
            [RpcValue::Bytes(bytes)] => {
                binary_arg = true;
                bytes.clone()
            }
            [single] => {
                let json = single.clone().json()?;
                serde_json::to_vec(&json).map_err(|e| SessionError::value(e.to_string()))?
            }
            _ => {
                let json = RpcValue::List(list).json()?;
                serde_json::to_vec(&json).map_err(|e| SessionError::value(e.to_string()))?
            }
        };
        let out = (self.callback)(method, &payload).map_err(|message| SessionError::Remote {
            name: "FastServiceError".into(),
            message,
            graph: None,
        })?;
        if binary_arg {
            return Ok(RpcValue::Bytes(out));
        }
        match String::from_utf8(out) {
            Ok(text) => Ok(RpcValue::Data(Json::String(text))),
            Err(err) => Ok(RpcValue::Bytes(err.into_bytes())),
        }
    }

    fn methods(&self) -> Option<Json> {
        self.methods.clone()
    }

    fn provider(&self) -> Option<String> {
        Some("host".into())
    }

    fn as_any(&self) -> Option<&dyn Any> {
        Some(self)
    }
}

/// Per-host table tracking only [`Disposer`] handles for fast native event
/// listeners and `host_key(name)` service registrations.
#[derive(Default)]
pub struct FastHostTable {
    next_listener_id: AtomicU64,
    listeners: Mutex<HashMap<u64, Disposer>>,
    services: Mutex<HashMap<String, Disposer>>,
}

impl FastHostTable {
    pub fn new() -> Self {
        Self {
            next_listener_id: AtomicU64::new(1),
            listeners: Mutex::new(HashMap::new()),
            services: Mutex::new(HashMap::new()),
        }
    }

    pub fn on_sync(&self, root: &Ctx, event: &str, cb: FastEventCallback) -> Result<u64, OpsError> {
        let _enter = root.handle().enter();
        let disposer = root
            .listen::<Args>()
            .name(event)
            .on_sync(move |ev: Arc<Args>, _: SyncCall<'_, Args>| {
                let borrowed: Option<&[u8]> = match ev.0.as_slice() {
                    [RpcValue::Bytes(bytes)] => Some(bytes.as_slice()),
                    [] => Some(&[]),
                    _ => None,
                };
                let owned: Vec<u8>;
                let slice = match borrowed {
                    Some(s) => s,
                    None => {
                        owned = serde_json::to_vec(&*ev).unwrap_or_default();
                        owned.as_slice()
                    }
                };
                match cb(slice) {
                    Ok(Some(bytes)) => Ok(Some(ArgValue(RpcValue::Bytes(bytes)))),
                    Ok(None) => Ok(None),
                    Err(msg) => Err(rutis::Error::msg(msg)),
                }
            })
            .map_err(|e| {
                OpsError::new(
                    codes::BAD_ARGUMENT,
                    "event_listen_failed",
                    e.to_string(),
                    false,
                    None,
                )
            })?;
        let id = self.next_listener_id.fetch_add(1, Ordering::Relaxed);
        self.listeners.lock().unwrap().insert(id, disposer);
        Ok(id)
    }

    pub fn off(&self, root: &Ctx, listener_id: u64) -> Result<bool, OpsError> {
        let Some(disposer) = self.listeners.lock().unwrap().remove(&listener_id) else {
            return Ok(false);
        };
        // `Disposer::dispose()` withdraws the listener from `EventBus`
        // synchronously on the calling thread before returning the cleanup future.
        let mut fut = disposer.dispose();
        let mut cx = Context::from_waker(Waker::noop());
        if matches!(fut.as_mut().poll(&mut cx), Poll::Pending) {
            root.handle().spawn(async move {
                let _ = fut.await;
            });
        }
        Ok(true)
    }

    pub fn bail(
        &self,
        root: &Ctx,
        event: &str,
        payload: &[u8],
    ) -> Result<Option<Vec<u8>>, OpsError> {
        let _enter = root.handle().enter();
        let res = root
            .named(event)
            .bail(Args(vec![RpcValue::Bytes(payload.to_vec())]))
            .map_err(|e| {
                OpsError::new(
                    codes::REMOTE_THROWN,
                    "event_bail_failed",
                    e.to_string(),
                    false,
                    None,
                )
            })?;
        match res {
            None => Ok(None),
            Some(ArgValue(RpcValue::Bytes(bytes))) => Ok(Some(bytes)),
            Some(ArgValue(other)) => {
                let json = other.json().map_err(OpsError::from_session)?;
                let bytes = serde_json::to_vec(&json)
                    .map_err(|e| OpsError::invalid_params(e.to_string()))?;
                Ok(Some(bytes))
            }
        }
    }

    pub fn emit(&self, root: &Ctx, event: &str, payload: &[u8]) -> Result<(), OpsError> {
        let _enter = root.handle().enter();
        root.named(event)
            .emit(Args(vec![RpcValue::Bytes(payload.to_vec())]))
            .map_err(|e| {
                OpsError::new(
                    codes::REMOTE_THROWN,
                    "event_emit_failed",
                    e.to_string(),
                    false,
                    None,
                )
            })
    }

    pub fn register_service(
        &self,
        root: &Ctx,
        name: &str,
        methods: Option<Vec<String>>,
        cb: FastServiceCallback,
    ) -> Result<(), OpsError> {
        if name.is_empty() {
            return Err(OpsError::invalid_params("service name cannot be empty"));
        }
        let previous = self.services.lock().unwrap().remove(name);
        if let Some(old) = previous {
            let _ = await_on_handle(root.handle(), old.dispose());
        }
        let service: Arc<dyn HostDispatch> = Arc::new(FastHostService::new(name, methods, cb));
        let disposer = {
            let _enter = root.handle().enter();
            root.provide_at(host_key(name), service).map_err(|e| {
                OpsError::new(
                    codes::EDIT_FAILED,
                    "service_provide_failed",
                    e.to_string(),
                    false,
                    None,
                )
            })?
        };
        self.services
            .lock()
            .unwrap()
            .insert(name.to_owned(), disposer);
        Ok(())
    }

    pub fn unregister_service(&self, root: &Ctx, name: &str) -> Result<bool, OpsError> {
        let Some(disposer) = self.services.lock().unwrap().remove(name) else {
            return Ok(false);
        };
        let _ = await_on_handle(root.handle(), disposer.dispose());
        Ok(true)
    }

    pub fn call_service(
        &self,
        root: &Ctx,
        name: &str,
        method: &str,
        payload: &[u8],
    ) -> Result<Vec<u8>, OpsError> {
        let service = root
            .get_at::<dyn HostDispatch>(&host_key(name))
            .ok_or_else(|| {
                OpsError::new(
                    codes::SERVICE_NOT_FOUND,
                    "service_not_found",
                    format!("no service named {name:?} is provided"),
                    false,
                    None,
                )
            })?;

        if let Some(fast) = service
            .as_any()
            .and_then(|any| any.downcast_ref::<FastHostService>())
        {
            return fast.call_direct(method, payload);
        }

        let args_json: Vec<Json> = if payload.is_empty() {
            Vec::new()
        } else {
            serde_json::from_slice(payload)
                .map_err(|e| OpsError::invalid_params(format!("invalid JSON args: {e}")))?
        };
        let root_owned = root.clone();
        let svc = name.to_owned();
        let mth = method.to_owned();
        let value = await_on_handle(root.handle(), async move {
            rutis_bridge::session::call_service::<rutis_bridge::session::Dynamic>(
                &root_owned,
                &svc,
                &mth,
                args_json,
            )
            .await
        })
        .map_err(OpsError::from_session)?;
        let json = value.0.json().map_err(OpsError::from_session)?;
        serde_json::to_vec(&json).map_err(|e| OpsError::invalid_params(e.to_string()))
    }
}

/// Drive `fut` to completion on `handle` safely from both non-Tokio FFI threads
/// and active multi-thread Tokio worker/test threads without nesting `block_on`.
pub(crate) fn await_on_handle<F>(handle: &tokio::runtime::Handle, fut: F) -> F::Output
where
    F: Future + Send + 'static,
    F::Output: Send + 'static,
{
    if tokio::runtime::Handle::try_current().is_err() {
        handle.block_on(fut)
    } else {
        let (tx, rx) = mpsc::sync_channel(1);
        handle.spawn(async move {
            let _ = tx.send(fut.await);
        });
        rx.recv()
            .expect("background task on multi-thread Tokio runtime panicked or dropped")
    }
}
