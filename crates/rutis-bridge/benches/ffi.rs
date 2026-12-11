//! Run with `cargo bench -p rutis-bridge --bench ffi`.
//! Measures real end-to-end FFI/bridge latency and throughput across Unix sockets
//! (`pipe::framed`), in-memory channels (`memory::pair`), `#[rutis::service]`
//! (`HostDispatch` / `BridgeWire`), large `Bytes` transfers, and multi-listener
//! cross-session event dispatch.
use std::hint::black_box;
#[cfg(unix)]
use std::os::unix::net::UnixStream;
use std::sync::Arc;
#[cfg(unix)]
use std::sync::Mutex;
use std::time::Instant;

#[cfg(unix)]
use rutis::events::{Call, SyncCall};
#[cfg(unix)]
use rutis::host::{BoxFuture, CtxHost, DynPlugin, Effect};
#[cfg(unix)]
use rutis::internal::CtxInternal;
#[cfg(unix)]
use rutis::{Ctx, Event};
use rutis_bridge::channel::{Channel, PeerId};
#[cfg(unix)]
use rutis_bridge::channel::{Close, Closer};
use rutis_bridge::memory;
#[cfg(unix)]
use rutis_bridge::pipe;
#[cfg(unix)]
use rutis_bridge::session::call_service;
use rutis_bridge::session::{Connection, Dispatch, Endpoint, Reply, Value};
#[cfg(unix)]
use rutis_bridge::{LocalId, Session};

#[cfg(unix)]
struct ShutUnix(Mutex<Option<UnixStream>>);
#[cfg(unix)]
impl Closer for ShutUnix {
    fn close(&self, _: Close) {
        if let Some(stream) = self.0.lock().unwrap().take() {
            let _ = stream.shutdown(std::net::Shutdown::Both);
        }
    }
}

#[cfg(unix)]
fn unix_channel_pair() -> (Channel, Channel) {
    let (a, b) = UnixStream::pair().unwrap();
    let make = |stream: UnixStream| {
        stream.set_nonblocking(false).unwrap();
        let reader = stream.try_clone().unwrap();
        let closer = Arc::new(ShutUnix(Mutex::new(Some(stream.try_clone().unwrap()))));
        pipe::framed(reader, stream, closer)
    };
    (make(a), make(b))
}

struct BenchDispatch;
impl Dispatch for BenchDispatch {
    fn invoke(&self, _peer: &Connection, _target: &str, method: &str, args: Value) -> Reply {
        match method {
            "echo_sync" => Ok(args),
            "echo_async" => Ok(Value::future(async move { Ok(args) })),
            "bytes_echo" => Ok(args),
            _ => Ok(Value::Undefined),
        }
    }
}

#[cfg(unix)]
#[derive(Clone, serde::Serialize, serde::Deserialize)]
pub struct RecordPayload {
    id: u64,
    tags: Vec<String>,
    entries: Vec<RecordItem>,
}

#[cfg(unix)]
#[derive(Clone, serde::Serialize, serde::Deserialize)]
pub struct RecordItem {
    key: String,
    value: String,
    score: f64,
    active: bool,
}

#[cfg(unix)]
fn make_payload_16kb() -> RecordPayload {
    let entries = (0..180)
        .map(|i| RecordItem {
            key: format!("field_key_{i:04}"),
            value: format!("payload_value_segment_{i:04}_abcdefghijklmnop"),
            score: i as f64 * 1.25,
            active: i % 2 == 0,
        })
        .collect();
    RecordPayload {
        id: 42,
        tags: vec![
            "alpha".into(),
            "beta".into(),
            "gamma".into(),
            "delta".into(),
        ],
        entries,
    }
}

#[cfg(unix)]
pub struct MarkedEcho;

#[cfg(unix)]
#[rutis::service(name = "marked_echo")]
impl MarkedEcho {
    pub fn echo_record(&self, payload: RecordPayload) -> RecordPayload {
        payload
    }
    pub async fn echo_small(&self, a: u64, b: u64) -> u64 {
        a.wrapping_add(b)
    }
}

#[cfg(unix)]
struct MarkedEchoPlugin;
#[cfg(unix)]
impl DynPlugin for MarkedEchoPlugin {
    fn name(&self) -> &str {
        "marked_echo_plugin"
    }
    fn apply<'a>(&'a self, ctx: &'a Ctx) -> BoxFuture<'a, Result<Effect, rutis::Error>> {
        Box::pin(async move {
            ctx.provide(MarkedEcho)?;
            Ok(Effect::Done)
        })
    }
}

#[cfg(unix)]
#[derive(Clone, serde::Serialize, serde::Deserialize)]
struct FanoutEvent {
    seq: u64,
    label: String,
}

#[cfg(unix)]
impl Event for FanoutEvent {
    const NAME: &'static str = "bench/fanout";
    type Value = u64;
}

fn percentile(samples: &mut [f64], q: f64) -> f64 {
    samples.sort_by(|a, b| a.total_cmp(b));
    let idx = ((samples.len() as f64 * q) as usize).min(samples.len().saturating_sub(1));
    samples[idx]
}

fn measure_samples(name: &str, warmup: usize, iterations: usize, mut f: impl FnMut(usize)) {
    for i in 0..warmup {
        f(i);
    }
    let mut samples = Vec::with_capacity(iterations);
    for i in 0..iterations {
        let start = Instant::now();
        f(i);
        samples.push(start.elapsed().as_nanos() as f64 / 1000.0);
    }
    let med = percentile(&mut samples, 0.50);
    let p99 = percentile(&mut samples, 0.99);
    println!("{name:38} median={med:10.2} us  p99={p99:10.2} us  (n={iterations})");
}

async fn open_pair(a: Channel, b: Channel) -> (Connection, Connection) {
    let ep_a = Endpoint::rust(PeerId::new("host").unwrap());
    let ep_b = Endpoint::rust(PeerId::new("peer").unwrap());
    let conn_a = Connection::open(a, Arc::new(BenchDispatch), ep_a).unwrap();
    let conn_b = Connection::open(b, Arc::new(BenchDispatch), ep_b).unwrap();
    conn_a.ready().await.unwrap();
    conn_b.ready().await.unwrap();
    (conn_a, conn_b)
}

#[cfg(unix)]
async fn wait_for_listeners(ctx: &Ctx, expected: usize) {
    for _ in 0..2000 {
        let (snapshot, disposer) = ctx.events().watch_table(ctx, |_| {}).unwrap();
        let count = snapshot
            .into_iter()
            .filter(|e| e.name == FanoutEvent::NAME)
            .count();
        let _ = disposer.dispose().await;
        if count >= expected {
            return;
        }
        tokio::time::sleep(std::time::Duration::from_millis(1)).await;
    }
    panic!("timed out waiting for {expected} remote listeners");
}

#[cfg(unix)]
async fn wait_for_service(ctx: &Ctx, name: &str) {
    for _ in 0..2000 {
        if call_service::<u64>(ctx, name, "echoSmall", (1u64, 2u64))
            .await
            .is_ok()
        {
            return;
        }
        tokio::time::sleep(std::time::Duration::from_millis(1)).await;
    }
    panic!("timed out waiting for remote service {name}");
}

fn main() {
    let rt = tokio::runtime::Builder::new_multi_thread()
        .worker_threads(4)
        .enable_all()
        .build()
        .unwrap();
    let _enter = rt.enter();

    let scale: usize = std::env::var("RUTIS_FFI_BENCH_SCALE")
        .ok()
        .and_then(|s| s.parse().ok())
        .unwrap_or(1)
        .max(1);

    println!("=== rutis-bridge FFI / IPC Benchmark (scale={scale}) ===");

    // 1. Direct Connection RPC over Unix socket pipe::framed
    let bytes_1mb = vec![0xABu8; 1 << 20];
    #[cfg(unix)]
    {
        let (u_a, u_b) = unix_channel_pair();
        let (conn_a, _conn_b) = rt.block_on(open_pair(u_a, u_b));

        measure_samples("pipe_rpc_small_sync", 200, 2000 * scale, |i| {
            let args = Value::List(vec![Value::Data(serde_json::json!(i))]);
            let res = conn_a.invoke("", "echo_sync", args).unwrap();
            black_box(res);
        });

        measure_samples("pipe_rpc_small_async", 200, 2000 * scale, |i| {
            let args = Value::List(vec![Value::Data(serde_json::json!(i))]);
            let res = rt.block_on(async {
                conn_a
                    .invoke_settled("", "echo_async", args)
                    .unwrap()
                    .await
                    .unwrap()
            });
            black_box(res);
        });

        measure_samples("pipe_rpc_bytes_1mb", 5, 40 * scale, |_| {
            let args = Value::List(vec![Value::Bytes(bytes_1mb.clone())]);
            let res = rt.block_on(async {
                conn_a
                    .invoke_settled("", "bytes_echo", args)
                    .unwrap()
                    .await
                    .unwrap()
            });
            black_box(res);
        });

        let bytes_20mb = vec![0xCDu8; 20 << 20];
        measure_samples("pipe_rpc_bytes_20mb", 1, 5 * scale, |_| {
            let args = Value::List(vec![Value::Bytes(bytes_20mb.clone())]);
            let res = rt.block_on(async {
                conn_a
                    .invoke_settled("", "bytes_echo", args)
                    .unwrap()
                    .await
                    .unwrap()
            });
            black_box(res);
        });
    }

    // 2. Direct Connection RPC over memory::pair (isolates codec & session from socket)
    let (m_a, m_b) = memory::pair();
    let (mconn_a, _mconn_b) = rt.block_on(open_pair(m_a, m_b));

    measure_samples("mem_rpc_small_async", 200, 2000 * scale, |i| {
        let args = Value::List(vec![Value::Data(serde_json::json!(i))]);
        let res = rt.block_on(async {
            mconn_a
                .invoke_settled("", "echo_async", args)
                .unwrap()
                .await
                .unwrap()
        });
        black_box(res);
    });

    measure_samples("mem_rpc_bytes_1mb", 5, 40 * scale, |_| {
        let args = Value::List(vec![Value::Bytes(bytes_1mb.clone())]);
        let res = rt.block_on(async {
            mconn_a
                .invoke_settled("", "bytes_echo", args)
                .unwrap()
                .await
                .unwrap()
        });
        black_box(res);
    });

    // 3. Full two-kernel Session over Unix socket: #[rutis::service] & 100-listener EventBus fanout
    #[cfg(unix)]
    {
        let (s_a, s_b) = unix_channel_pair();
        let host_root = Ctx::root().unwrap();
        let peer_root = Ctx::root().unwrap();
        host_root
            .provide(LocalId(PeerId::new("host").unwrap()))
            .unwrap();
        peer_root
            .provide(LocalId(PeerId::new("peer").unwrap()))
            .unwrap();
        let svc_plugin = peer_root.plugin(MarkedEchoPlugin);
        rt.block_on(async { (&svc_plugin).await.unwrap() });
        let sess_a = host_root.plugin(Session::new(s_a));
        let sess_b = peer_root.plugin(Session::new(s_b));
        rt.block_on(async {
            let (ra, rb) = tokio::join!(&sess_a, &sess_b);
            ra.unwrap();
            rb.unwrap();
        });

        rt.block_on(wait_for_service(&host_root, "marked_echo"));

        measure_samples("session_marked_small_async", 200, 2000 * scale, |i| {
            let out: u64 = rt
                .block_on(call_service(
                    &host_root,
                    "marked_echo",
                    "echoSmall",
                    (i as u64, 7u64),
                ))
                .unwrap();
            black_box(out);
        });

        let payload_16kb = make_payload_16kb();
        measure_samples("session_marked_json_16kb", 50, 500 * scale, |_| {
            let out: RecordPayload = rt
                .block_on(call_service(
                    &host_root,
                    "marked_echo",
                    "echoRecord",
                    (payload_16kb.clone(),),
                ))
                .unwrap();
            black_box(out);
        });

        // Register 100 listeners on peer_root; only the 100th returns Some(ev.seq)
        let mut disposers = Vec::with_capacity(100);
        for idx in 0..100usize {
            if idx == 99 {
                disposers.push(
                    peer_root
                        .on_sync::<FanoutEvent>(
                            move |ev: Arc<FanoutEvent>, _: SyncCall<'_, FanoutEvent>| {
                                Ok(Some(ev.seq))
                            },
                        )
                        .unwrap(),
                );
            } else {
                disposers.push(
                    peer_root
                        .on_sync::<FanoutEvent>(
                            move |_ev: Arc<FanoutEvent>, _: SyncCall<'_, FanoutEvent>| Ok(None),
                        )
                        .unwrap(),
                );
            }
        }
        rt.block_on(wait_for_listeners(&host_root, 100));

        let sample_ev = FanoutEvent {
            seq: 1,
            label: "fanout_payload".into(),
        };

        measure_samples("session_fanout_100_bail", 5, 50 * scale, |i| {
            let mut ev = sample_ev.clone();
            ev.seq = i as u64;
            let out = host_root.bail(ev).unwrap();
            assert_eq!(out, Some(i as u64));
            black_box(out);
        });

        measure_samples("session_fanout_100_serial", 5, 50 * scale, |i| {
            let mut ev = sample_ev.clone();
            ev.seq = i as u64;
            let out = rt.block_on(host_root.serial(ev)).unwrap();
            assert_eq!(out, Some(i as u64));
            black_box(out);
        });

        measure_samples("session_fanout_100_parallel", 5, 50 * scale, |i| {
            let mut ev = sample_ev.clone();
            ev.seq = i as u64;
            rt.block_on(host_root.parallel(ev)).unwrap();
        });

        // Replace with 1 async listener for burst-1000 emit throughput benchmark
        for d in disposers {
            rt.block_on(d.dispose()).unwrap();
        }
        let burst_count = Arc::new(std::sync::atomic::AtomicUsize::new(0));
        let burst_notify = Arc::new(tokio::sync::Notify::new());
        let bc = burst_count.clone();
        let bn = burst_notify.clone();
        let _burst_d = peer_root
            .on::<FanoutEvent>(move |_ev: Arc<FanoutEvent>, _call: Call<FanoutEvent>| {
                let bc = bc.clone();
                let bn = bn.clone();
                async move {
                    if bc.fetch_add(1, std::sync::atomic::Ordering::AcqRel) + 1 == 1000 {
                        bn.notify_one();
                    }
                    Ok(None)
                }
            })
            .unwrap();
        rt.block_on(wait_for_listeners(&host_root, 1));

        measure_samples("session_burst_1000_emit", 2, 10 * scale, |_| {
            burst_count.store(0, std::sync::atomic::Ordering::Release);
            rt.block_on(async {
                for seq in 0..1000u64 {
                    host_root
                        .emit(FanoutEvent {
                            seq,
                            label: "burst".into(),
                        })
                        .unwrap();
                }
                while burst_count.load(std::sync::atomic::Ordering::Acquire) < 1000 {
                    burst_notify.notified().await;
                }
            });
        });

        drop(_burst_d);
        drop(sess_a);
        drop(sess_b);
        drop(svc_plugin);
    }

    // 4. Shared-memory ring buffer transport (pipe::shm::pair)
    #[cfg(unix)]
    {
        let bytes_20mb = vec![0xCDu8; 20 << 20];
        let payload_16kb = make_payload_16kb();
        let sample_ev = FanoutEvent {
            seq: 1,
            label: "fanout_payload".into(),
        };
        let (shm_a, shm_b) = pipe::shm::pair().unwrap();
        let (sconn_a, _sconn_b) = rt.block_on(open_pair(shm_a, shm_b));

        measure_samples("shm_rpc_small_sync", 200, 2000 * scale, |i| {
            let args = Value::List(vec![Value::Data(serde_json::json!(i))]);
            let res = sconn_a.invoke("", "echo_sync", args).unwrap();
            black_box(res);
        });

        measure_samples("shm_rpc_small_async", 200, 2000 * scale, |i| {
            let args = Value::List(vec![Value::Data(serde_json::json!(i))]);
            let res = rt.block_on(async {
                sconn_a
                    .invoke_settled("", "echo_async", args)
                    .unwrap()
                    .await
                    .unwrap()
            });
            black_box(res);
        });

        measure_samples("shm_rpc_bytes_1mb", 5, 40 * scale, |_| {
            let args = Value::List(vec![Value::Bytes(bytes_1mb.clone())]);
            let res = rt.block_on(async {
                sconn_a
                    .invoke_settled("", "bytes_echo", args)
                    .unwrap()
                    .await
                    .unwrap()
            });
            black_box(res);
        });

        measure_samples("shm_rpc_bytes_20mb", 1, 5 * scale, |_| {
            let args = Value::List(vec![Value::Bytes(bytes_20mb.clone())]);
            let res = rt.block_on(async {
                sconn_a
                    .invoke_settled("", "bytes_echo", args)
                    .unwrap()
                    .await
                    .unwrap()
            });
            black_box(res);
        });

        let (ss_a, ss_b) = pipe::shm::pair().unwrap();
        let shost = Ctx::root().unwrap();
        let speer = Ctx::root().unwrap();
        shost
            .provide(LocalId(PeerId::new("host").unwrap()))
            .unwrap();
        speer
            .provide(LocalId(PeerId::new("peer").unwrap()))
            .unwrap();
        let ssvc = speer.plugin(MarkedEchoPlugin);
        rt.block_on(async { (&ssvc).await.unwrap() });
        let ssess_a = shost.plugin(Session::new(ss_a));
        let ssess_b = speer.plugin(Session::new(ss_b));
        rt.block_on(async {
            let (ra, rb) = tokio::join!(&ssess_a, &ssess_b);
            ra.unwrap();
            rb.unwrap();
        });
        rt.block_on(wait_for_service(&shost, "marked_echo"));

        measure_samples("shm_session_marked_small_async", 200, 2000 * scale, |i| {
            let out: u64 = rt
                .block_on(call_service(
                    &shost,
                    "marked_echo",
                    "echoSmall",
                    (i as u64, 7u64),
                ))
                .unwrap();
            black_box(out);
        });

        measure_samples("shm_session_marked_json_16kb", 50, 500 * scale, |_| {
            let out: RecordPayload = rt
                .block_on(call_service(
                    &shost,
                    "marked_echo",
                    "echoRecord",
                    (payload_16kb.clone(),),
                ))
                .unwrap();
            black_box(out);
        });

        let mut sdisposers = Vec::with_capacity(100);
        for idx in 0..100usize {
            if idx == 99 {
                sdisposers.push(
                    speer
                        .on_sync::<FanoutEvent>(
                            move |ev: Arc<FanoutEvent>, _: SyncCall<'_, FanoutEvent>| {
                                Ok(Some(ev.seq))
                            },
                        )
                        .unwrap(),
                );
            } else {
                sdisposers.push(
                    speer
                        .on_sync::<FanoutEvent>(
                            move |_ev: Arc<FanoutEvent>, _: SyncCall<'_, FanoutEvent>| Ok(None),
                        )
                        .unwrap(),
                );
            }
        }
        rt.block_on(wait_for_listeners(&shost, 100));

        measure_samples("shm_session_fanout_100_bail", 5, 50 * scale, |i| {
            let mut ev = sample_ev.clone();
            ev.seq = i as u64;
            let out = shost.bail(ev).unwrap();
            assert_eq!(out, Some(i as u64));
            black_box(out);
        });

        measure_samples("shm_session_fanout_100_serial", 5, 50 * scale, |i| {
            let mut ev = sample_ev.clone();
            ev.seq = i as u64;
            let out = rt.block_on(shost.serial(ev)).unwrap();
            assert_eq!(out, Some(i as u64));
            black_box(out);
        });

        measure_samples("shm_session_fanout_100_parallel", 5, 50 * scale, |i| {
            let mut ev = sample_ev.clone();
            ev.seq = i as u64;
            rt.block_on(shost.parallel(ev)).unwrap();
        });

        for d in sdisposers {
            rt.block_on(d.dispose()).unwrap();
        }
        drop(ssess_a);
        drop(ssess_b);
        drop(ssvc);
    }
}
