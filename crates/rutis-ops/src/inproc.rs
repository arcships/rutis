//! In-process runtime plugin mounting a `rutis_bridge::Session` under a marked
//! row so `SessionResolver` resolves `<name>:<plugin>` without spawning an OS
//! child process.

use std::path::PathBuf;
use std::sync::Mutex;

use rutis::host::{BoxFuture, CtxHost, DynPlugin, Effect, ErrorKind, FiberState};
use rutis::internal::CtxInternal;
use rutis::{Ctx, Error};
use rutis_bridge::runtime::{RuntimeHandle, RuntimeStates, UndeclaredPolicy};
use rutis_bridge::session::SessionOptions;
use rutis_bridge::{session_key, Channel, Close, Session};

/// Mounts an in-process [`Channel`] as the local runtime `row` inside a
/// `rutis_host::Host`.
///
/// Mirrors `rutis_host::connect::SpawnPlugin` lifecycle semantics:
/// 1. Marks the fiber with `ctx.mark_row(&self.row)` so `SessionHandle::ready`
///    publishes `session_key(&self.row)` for `SessionResolver`.
/// 2. Tracks `RuntimeStates` (`Starting -> Ready -> Down/Idle`) so
///    `Host::runtimes_ready` (`host.waitReady`) and `Loader::status` report the
///    embedded language runtime identically to spawned runtimes.
pub struct InProcessRuntimePlugin {
    row: String,
    label: String,
    channel: Mutex<Option<Channel>>,
    states: RuntimeStates,
    options: SessionOptions,
    undeclared: UndeclaredPolicy,
}

impl InProcessRuntimePlugin {
    pub fn new(row: impl Into<String>, anchor: PathBuf, channel: Channel) -> Self {
        let row = row.into();
        let label = format!("rutis-ops/inproc-runtime/{row}");
        let states = RuntimeStates::new(row.clone(), anchor);
        Self {
            row,
            label,
            channel: Mutex::new(Some(channel)),
            states,
            options: SessionOptions::from_environment(),
            undeclared: UndeclaredPolicy::default(),
        }
    }

    pub fn handle(&self) -> RuntimeHandle {
        self.states.handle()
    }

    fn fail(&self, why: String) -> Error {
        self.states.failed(why.clone());
        Error::from(ErrorKind::PluginFailed(why.into()))
    }
}

impl DynPlugin for InProcessRuntimePlugin {
    fn platform(&self) -> bool {
        true
    }

    fn name(&self) -> &str {
        &self.label
    }

    fn apply<'a>(&'a self, ctx: &'a Ctx) -> BoxFuture<'a, Result<Effect, Error>> {
        Box::pin(async move {
            ctx.mark_row(&self.row)?;
            self.states.announce(ctx);
            self.states.starting();

            let Some(channel) = self.channel.lock().unwrap().take() else {
                return Err(self.fail(format!(
                    "in-process runtime {} channel already consumed",
                    self.row
                )));
            };
            let closer = channel.closer.clone();
            let session = ctx.plugin(
                Session::new(channel)
                    .options(self.options.clone())
                    .undeclared(self.undeclared.clone()),
            );

            let mut watch = session.watch();
            loop {
                let snapshot = watch.borrow_and_update().clone();
                match snapshot.state {
                    FiberState::Active => break,
                    FiberState::Failed | FiberState::Disposed => {
                        let why = snapshot.error.map(|e| e.to_string()).unwrap_or_else(|| {
                            "in-process runtime session ended during greeting".into()
                        });
                        return Err(self.fail(why));
                    }
                    _ => {}
                }
                tokio::select! {
                    changed = watch.changed() => {
                        if changed.is_err() {
                            return Err(self.fail("in-process runtime session closed before ready".into()));
                        }
                    }
                    () = ctx.cancelled() => {
                        closer.close(Close::Done);
                        self.states.stopped();
                        return Ok(Effect::Done);
                    }
                }
            }

            let key = session_key(&self.row);
            let process = match ctx.get_at(&key).and_then(|h| h.process()) {
                Some(p) => p,
                None => {
                    let deadline = tokio::time::Instant::now() + std::time::Duration::from_secs(5);
                    loop {
                        if let Some(p) = ctx.get_at(&key).and_then(|h| h.process()) {
                            break p;
                        }
                        let snap = watch.borrow().clone();
                        if matches!(snap.state, FiberState::Failed | FiberState::Disposed) {
                            let why = snap
                                .error
                                .map(|e| e.to_string())
                                .unwrap_or_else(|| "in-process runtime session closed".into());
                            return Err(self.fail(why));
                        }
                        if tokio::time::Instant::now() >= deadline {
                            return Err(self.fail(format!(
                                "in-process runtime {} greeted without runtime capability",
                                self.row
                            )));
                        }
                        tokio::select! {
                            () = tokio::time::sleep(std::time::Duration::from_millis(5)) => {}
                            () = ctx.cancelled() => {
                                closer.close(Close::Done);
                                self.states.stopped();
                                return Ok(Effect::Done);
                            }
                        }
                    }
                }
            };
            self.states.ready(process);

            let states_after = self.states.clone();
            let owner = ctx.clone();
            let watcher = tokio::spawn(async move {
                let mut watch = session.watch();
                let _ = watch
                    .wait_for(|snap| {
                        matches!(snap.state, FiberState::Failed | FiberState::Disposed)
                    })
                    .await;
                if !owner.cancellation_token().is_cancelled() {
                    let snap = watch.borrow().clone();
                    let reason = snap
                        .error
                        .map(|e| e.to_string())
                        .unwrap_or_else(|| "in-process runtime channel closed".into());
                    states_after.failed(reason);
                }
            });

            let states_cleanup = self.states.clone();
            Ok(Effect::Disposer(Box::new(move || {
                watcher.abort();
                closer.close(Close::Done);
                states_cleanup.stopped();
                Ok(())
            })))
        })
    }
}
