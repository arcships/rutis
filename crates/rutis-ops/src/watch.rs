//! Live `Host` lifecycle event streaming (`host.watch`).

use rutis::host::diagnostics::{ServiceChange, ServiceChanged};
use rutis::host::{CtxHost, FiberStatusChanged};
use rutis::{Ctx, Disposer};
use rutis_loader::report::LoaderChanged;
use serde_json::Value;
use tokio::sync::{broadcast, mpsc};
use tokio_util::sync::CancellationToken;

use crate::dto::{fiber_state_label, HostWatchEventDto, HostWatchRequest};
use crate::frame::{FrameStream, Outcome, StreamFrame};

pub fn watch_host(
    root: Ctx,
    errors: &broadcast::Sender<String>,
    req: HostWatchRequest,
    abort: Option<CancellationToken>,
) -> FrameStream {
    let (tx, rx) = mpsc::unbounded_channel::<HostWatchEventDto>();
    let mut disposers: Vec<Disposer> = Vec::new();
    let _enter = root.handle().enter();

    if req.loader {
        let tx_loader = tx.clone();
        if let Ok(d) = root.listen::<LoaderChanged>().on_sync(move |ev, _| {
            if let Ok(detail) = serde_json::to_value(&*ev) {
                let _ = tx_loader.send(HostWatchEventDto::LoaderChanged { detail });
            }
            Ok(None)
        }) {
            disposers.push(d);
        }
    }
    if req.services {
        let tx_svc = tx.clone();
        if let Ok(d) = root.listen::<ServiceChanged>().on_sync(move |ev, _| {
            let change = match ev.change {
                ServiceChange::Provided => "provided",
                ServiceChange::Removed => "removed",
                _ => "changed",
            };
            let _ = tx_svc.send(HostWatchEventDto::ServiceChanged {
                key: ev.key.describe(),
                change: change.to_owned(),
            });
            Ok(None)
        }) {
            disposers.push(d);
        }
    }
    if req.fibers {
        let tx_fib = tx.clone();
        if let Ok(d) = root.listen::<FiberStatusChanged>().on_sync(move |ev, _| {
            let plugin_id = serde_json::to_value(ev.plugin_id)
                .ok()
                .and_then(|v| v.as_u64())
                .unwrap_or(0);
            let _ = tx_fib.send(HostWatchEventDto::FiberStatus {
                plugin_id,
                from: fiber_state_label(ev.from).to_owned(),
                to: fiber_state_label(ev.to).to_owned(),
            });
            Ok(None)
        }) {
            disposers.push(d);
        }
    }
    drop(tx);

    let err_rx = req.errors.then(|| errors.subscribe());

    Box::pin(futures_util::stream::unfold(
        WatchState {
            rx,
            err_rx,
            abort,
            root,
            disposers,
            seq: 0,
            done: false,
        },
        |mut st| async move {
            if st.done {
                return None;
            }
            let abort_fut = async {
                match &st.abort {
                    Some(tok) => tok.cancelled().await,
                    None => std::future::pending::<()>().await,
                }
            };
            let err_fut = async {
                match &mut st.err_rx {
                    Some(erx) => erx.recv().await.ok(),
                    None => std::future::pending::<Option<String>>().await,
                }
            };
            tokio::select! {
                biased;
                () = abort_fut => {
                    if let Ok(ev) = st.rx.try_recv() {
                        let seq = st.seq;
                        st.seq += 1;
                        let data = serde_json::to_value(ev).unwrap_or(Value::Null);
                        return Some((StreamFrame::Event { seq, data }, st));
                    }
                    st.cleanup().await;
                    let seq = st.seq;
                    st.done = true;
                    Some((
                        StreamFrame::End {
                            seq,
                            outcome: Outcome::Cancelled,
                            error: None,
                        },
                        st,
                    ))
                }
                maybe_ev = st.rx.recv() => match maybe_ev {
                    Some(ev) => {
                        let seq = st.seq;
                        st.seq += 1;
                        let data = serde_json::to_value(ev).unwrap_or(Value::Null);
                        Some((StreamFrame::Event { seq, data }, st))
                    }
                    None => {
                        st.cleanup().await;
                        let seq = st.seq;
                        st.done = true;
                        Some((
                            StreamFrame::End {
                                seq,
                                outcome: Outcome::Completed,
                                error: None,
                            },
                            st,
                        ))
                    }
                },
                Some(msg) = err_fut => {
                    let seq = st.seq;
                    st.seq += 1;
                    let data = serde_json::to_value(HostWatchEventDto::KernelError {
                        message: msg,
                    })
                    .unwrap_or(Value::Null);
                    Some((StreamFrame::Event { seq, data }, st))
                }
            }
        },
    ))
}

struct WatchState {
    rx: mpsc::UnboundedReceiver<HostWatchEventDto>,
    err_rx: Option<broadcast::Receiver<String>>,
    abort: Option<CancellationToken>,
    root: Ctx,
    disposers: Vec<Disposer>,
    seq: u64,
    done: bool,
}

impl WatchState {
    async fn cleanup(&mut self) {
        let disposers = std::mem::take(&mut self.disposers);
        for d in disposers {
            let _ = d.dispose().await;
        }
    }
}

impl Drop for WatchState {
    fn drop(&mut self) {
        let disposers = std::mem::take(&mut self.disposers);
        for d in disposers {
            let fut = d.dispose();
            self.root.handle().spawn(async move {
                let _ = fut.await;
            });
        }
    }
}
