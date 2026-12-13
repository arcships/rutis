use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::Arc;
use std::time::Duration;

use futures_util::StreamExt;
use rutis::host::CtxHost;
use rutis::{Ctx, Plugin};
use rutis_bridge::channel::RecvIntoOutcome;
use rutis_bridge::session::{call_service, host_key};
use rutis_bridge::{Close, LocalId, PeerId, PluginCatalog, Session, StaticCatalog};
use rutis_loader::Builtins;
use rutis_ops::channel::{pack_batch, unpack_batch};
use rutis_ops::dispatch::Dispatcher;
use rutis_ops::envelope::codes;
use rutis_ops::frame::{Outcome, StreamFrame};
use rutis_ops::handle::{Entry, HandleId, HandleRegistry, Owner};
use rutis_ops::host_ops::HostStartExtra;
use rutis_ops::manifest::{manifest, manifest_digest};
use rutis_ops::op::{OpMode, ABI_VERSION, OPS_VERSION};
use serde_json::json;

struct DependentBuiltinPlugin {
    loads: Arc<AtomicUsize>,
}

impl Plugin for DependentBuiltinPlugin {
    type Deps = ();

    async fn apply(&self, _ctx: &Ctx, (): ()) -> Result<(), rutis::Error> {
        self.loads.fetch_add(1, Ordering::SeqCst);
        Ok(())
    }
}

#[test]
fn manifest_is_deterministic_and_covers_every_registered_op() {
    let m1 = manifest();
    let m2 = manifest();
    assert_eq!(m1.abi_version, ABI_VERSION);
    assert_eq!(m1.ops_version, OPS_VERSION);
    assert_eq!(m1.digest.len(), 64);
    assert!(m1.digest.chars().all(|c| c.is_ascii_hexdigit()));
    assert_eq!(m1.digest, manifest_digest());
    assert_eq!(m1.digest, m2.digest);

    let j1 = serde_json::to_string(&m1).expect("serialize manifest 1");
    let j2 = serde_json::to_string(&m2).expect("serialize manifest 2");
    assert_eq!(j1, j2);

    let dispatcher = Dispatcher::new();
    let descriptors = dispatcher.descriptors();
    assert_eq!(m1.ops.len(), descriptors.len());
    assert!(m1.ops.len() >= 20);

    for desc in descriptors {
        let entry = m1
            .ops
            .iter()
            .find(|op| op.name == desc.name)
            .unwrap_or_else(|| panic!("missing op in manifest: {}", desc.name));
        assert_eq!(entry.mode, desc.mode);
        assert!(m1.schemas.contains_key(desc.request.name));
        assert!(m1.schemas.contains_key(desc.response.name));
        match desc.mode {
            OpMode::Call => assert!(desc.stream_event.is_none()),
            OpMode::Stream => {
                let ev = desc
                    .stream_event
                    .expect("stream op must declare stream_event");
                assert!(m1.schemas.contains_key(ev.name));
            }
        }
    }
}

#[test]
fn handle_registry_enforces_owner_isolation_idempotent_drop_and_u64_string_wire() {
    let large = HandleId(9_007_199_254_740_993);
    let encoded = serde_json::to_string(&large).expect("encode HandleId");
    assert_eq!(encoded, "\"9007199254740993\"");
    let decoded_str: HandleId = serde_json::from_str(&encoded).expect("decode string HandleId");
    assert_eq!(decoded_str, large);
    let decoded_num: HandleId = serde_json::from_str("42").expect("decode numeric HandleId");
    assert_eq!(decoded_num, HandleId(42));

    let registry = HandleRegistry::new();
    let owner_a = registry.next_owner();
    let owner_b = registry.next_owner();
    assert_ne!(owner_a, owner_b);
    assert_ne!(owner_a, Owner::DEFAULT);

    assert!(registry.drop_handle(owner_a, HandleId::GLOBAL).is_none());

    let tok_a = tokio_util::sync::CancellationToken::new();
    let id_a1 = registry.insert(owner_a, Entry::Abort(tok_a));
    let (ch_l, ch_r) = rutis_bridge::memory::pair();
    let id_a2 = registry.insert(
        owner_a,
        Entry::Channel(Arc::new(rutis_ops::channel::ManagedChannel::new(ch_l))),
    );
    let id_b1 = registry.insert(
        owner_b,
        Entry::Channel(Arc::new(rutis_ops::channel::ManagedChannel::new(ch_r))),
    );
    assert!(id_a1.0 >= 1);
    assert!(id_a2.0 > id_a1.0);
    assert!(id_b1.0 > id_a2.0);

    // Cross-owner lookup returns identical INVALID_HANDLE shape as nonexistent handle.
    let err_foreign = registry
        .get_abort(owner_b, id_a1)
        .expect_err("foreign owner must not access handle");
    let err_missing = registry
        .get_abort(owner_b, HandleId(999_999))
        .expect_err("missing handle must fail");
    assert_eq!(err_foreign.0.code, codes::INVALID_HANDLE);
    assert_eq!(err_missing.0.code, codes::INVALID_HANDLE);
    assert_eq!(err_foreign.0.kind, err_missing.0.kind);
    assert_eq!(err_foreign.0.details, None);

    // Same-owner wrong kind reports expected vs actual kind.
    let err_kind = registry
        .get_host(owner_a, id_a1)
        .expect_err("wrong kind must fail");
    assert_eq!(err_kind.0.code, codes::INVALID_HANDLE);
    assert!(err_kind.0.details.is_some());

    // Foreign drop is a no-op; owner drop succeeds once and is idempotent thereafter.
    assert!(registry.drop_handle(owner_b, id_a1).is_none());
    assert!(registry.drop_handle(owner_a, id_a1).is_some());
    assert!(registry.drop_handle(owner_a, id_a1).is_none());

    // Monotonic IDs never reuse dropped slots.
    let id_a3 = registry.insert(
        owner_a,
        Entry::Abort(tokio_util::sync::CancellationToken::new()),
    );
    assert!(id_a3.0 > id_b1.0);

    // release_owner removes only owner_a's remaining handles.
    let released_a = registry.release_owner(owner_a);
    assert_eq!(released_a.len(), 2);
    assert!(registry.get_channel(owner_b, id_b1).is_ok());
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn dispatcher_rejects_unknown_ops_unknown_fields_mode_mismatch_and_aborted_calls() {
    let dispatcher = Dispatcher::new();
    let owner = Owner::DEFAULT;

    // system.ping succeeds.
    let pong_raw = dispatcher
        .call(owner, HandleId::GLOBAL, "system.ping", "{}", None)
        .await
        .expect("system.ping");
    let pong: serde_json::Value = serde_json::from_str(&pong_raw).expect("valid JSON");
    assert_eq!(pong["abiVersion"], ABI_VERSION);
    assert_eq!(pong["manifestDigest"], manifest_digest());

    // Unknown op -> INVALID_OP.
    let err = dispatcher
        .call(owner, HandleId::GLOBAL, "system.nonexistent", "{}", None)
        .await
        .expect_err("unknown op");
    assert_eq!(err.0.code, codes::INVALID_OP);

    // Unknown field -> INVALID_PARAMS.
    let err = dispatcher
        .call(
            owner,
            HandleId::GLOBAL,
            "system.ping",
            r#"{"unexpectedField":123}"#,
            None,
        )
        .await
        .expect_err("unknown field");
    assert_eq!(err.0.code, codes::INVALID_PARAMS);

    // Calling call() on a stream op -> MODE_MISMATCH.
    let err = dispatcher
        .call(owner, HandleId(1), "host.watch", "{}", None)
        .await
        .expect_err("stream op via call");
    assert_eq!(err.0.code, codes::MODE_MISMATCH);

    // Calling stream() on a call op -> single terminal Errored End frame.
    let mut stream = dispatcher.stream(owner, HandleId::GLOBAL, "system.ping", "{}", None);
    let first = stream.next().await.expect("terminal frame");
    match first {
        StreamFrame::End {
            seq,
            outcome,
            error,
        } => {
            assert_eq!(seq, 0);
            assert_eq!(outcome, Outcome::Errored);
            assert_eq!(error.expect("error envelope").code, codes::MODE_MISMATCH);
        }
        other => panic!("expected terminal End frame, got {other:?}"),
    }
    assert!(stream.next().await.is_none());

    // Pre-cancelled Abort handle -> ABORTED.
    let abort_json = dispatcher
        .call(owner, HandleId::GLOBAL, "abort.create", "{}", None)
        .await
        .expect("abort.create");
    let abort_val: serde_json::Value = serde_json::from_str(&abort_json).unwrap();
    let abort_id: HandleId = serde_json::from_value(abort_val["abort"].clone()).unwrap();
    dispatcher
        .call(owner, abort_id, "abort.cancel", "{}", None)
        .await
        .expect("abort.cancel");

    let err = dispatcher
        .call(owner, HandleId::GLOBAL, "system.ping", "{}", Some(abort_id))
        .await
        .expect_err("pre-cancelled call must fail");
    assert_eq!(err.0.code, codes::ABORTED);
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn channel_batch_and_recv_into_work_across_memory_and_shm_transports() {
    let dispatcher = Dispatcher::new();
    let owner = Owner::DEFAULT;

    let mut pairs: Vec<(&str, HandleId, HandleId)> = Vec::new();

    let mem_res: serde_json::Value = serde_json::from_str(
        &dispatcher
            .call(owner, HandleId::GLOBAL, "channel.memoryPair", "{}", None)
            .await
            .expect("channel.memoryPair"),
    )
    .unwrap();
    pairs.push((
        "memory",
        serde_json::from_value(mem_res["left"].clone()).unwrap(),
        serde_json::from_value(mem_res["right"].clone()).unwrap(),
    ));

    #[cfg(unix)]
    {
        let shm_res: serde_json::Value = serde_json::from_str(
            &dispatcher
                .call(
                    owner,
                    HandleId::GLOBAL,
                    "channel.shmPair",
                    r#"{"ringCapacity":65536}"#,
                    None,
                )
                .await
                .expect("channel.shmPair"),
        )
        .unwrap();
        pairs.push((
            "shmPair",
            serde_json::from_value(shm_res["left"].clone()).unwrap(),
            serde_json::from_value(shm_res["right"].clone()).unwrap(),
        ));

        let created: serde_json::Value = serde_json::from_str(
            &dispatcher
                .call(
                    owner,
                    HandleId::GLOBAL,
                    "channel.shmCreate",
                    r#"{"ringCapacity":65536}"#,
                    None,
                )
                .await
                .expect("channel.shmCreate"),
        )
        .unwrap();
        let attach_req = json!({
            "shmFd": created["shmFd"],
            "sendWakeFd": created["peerSendWakeFd"],
            "recvWakeFd": created["peerRecvWakeFd"],
        });
        let attached: serde_json::Value = serde_json::from_str(
            &dispatcher
                .call(
                    owner,
                    HandleId::GLOBAL,
                    "channel.shmAttach",
                    &attach_req.to_string(),
                    None,
                )
                .await
                .expect("channel.shmAttach"),
        )
        .unwrap();
        pairs.push((
            "shmCrossProcess",
            serde_json::from_value(created["hostChannel"].clone()).unwrap(),
            serde_json::from_value(attached["channel"].clone()).unwrap(),
        ));
    }

    for (label, left_id, right_id) in pairs {
        let left = dispatcher
            .registry()
            .get_channel(owner, left_id)
            .expect(label);
        let right = dispatcher
            .registry()
            .get_channel(owner, right_id)
            .expect(label);

        // Non-blocking drain on empty open channel returns empty packed buffer immediately.
        let empty = right
            .try_recv_batch_packed(64, 65536)
            .expect(label)
            .expect("channel open");
        assert!(empty.is_empty(), "{label}: expected empty batch");

        // Timed recv on empty channel times out accurately.
        let timeout_err = right
            .recv(Some(Duration::from_millis(15)))
            .expect_err("expected timeout");
        assert_eq!(timeout_err.0.code, codes::RECV_TIMEOUT, "{label}");

        // Zero-alloc recv_into reports TooSmall without dropping frame, then succeeds on retry.
        let sample = b"zero-alloc-direct-buffer-frame";
        left.send(sample).expect(label);
        let mut tiny = [0u8; 4];
        let outcome = right
            .recv_into(&mut tiny, Some(Duration::from_millis(200)))
            .expect(label);
        assert_eq!(
            outcome,
            RecvIntoOutcome::TooSmall {
                needed: sample.len()
            },
            "{label}"
        );
        let mut full = [0u8; 64];
        let outcome = right
            .recv_into(&mut full, Some(Duration::from_millis(200)))
            .expect(label);
        assert_eq!(outcome, RecvIntoOutcome::Frame(sample.len()), "{label}");
        assert_eq!(&full[..sample.len()], sample, "{label}");

        // Batch send + immediate batch drain (without coalescing sleep).
        let frames_owned: Vec<Vec<u8>> = (0..12u8).map(|i| vec![i; (i as usize + 1) * 7]).collect();
        let frame_refs: Vec<&[u8]> = frames_owned.iter().map(Vec::as_slice).collect();
        let packed_in = pack_batch(&frame_refs);
        let count = left.send_batch_packed(&packed_in).expect(label);
        assert_eq!(count, 12, "{label}");

        let packed_out = right
            .recv_batch_packed(Some(Duration::from_millis(500)), 64, 1 << 20)
            .expect(label)
            .expect("frames available");
        let unpacked = unpack_batch(&packed_out).expect(label);
        assert_eq!(unpacked, frame_refs, "{label}");

        // Close with rejection propagates CHANNEL_REJECTED to peer.
        left.close(Close::Rejected("bad-token".into()));
        let closed_err = right
            .recv(Some(Duration::from_millis(200)))
            .expect_err("expected rejected error");
        assert_eq!(closed_err.0.code, codes::CHANNEL_REJECTED, "{label}");
    }
}

#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
async fn host_e2e_local_runtime_native_service_injection_watch_and_lifecycle() {
    let dispatcher = Dispatcher::new();
    let owner = Owner::DEFAULT;

    let consumer_loads = Arc::new(AtomicUsize::new(0));
    let loads_for_builtin = consumer_loads.clone();

    // Start ManagedHost with a builtin Rust plugin `test/db-consumer` AND an in-process
    // localRuntime `"ext"`, verifying non-blocking host.start + native service injection.
    let host_id = dispatcher
        .start_host_with_extra(
            owner,
            serde_json::from_value(json!({
                "config": {
                    "id": "app-host",
                    "observability": { "mode": "metrics" },
                    "rows": [
                        {
                            "id": "consumer",
                            "name": "test/db-consumer",
                            "inject": ["db"]
                        }
                    ]
                },
                "localRuntime": {
                    "name": "ext"
                }
            }))
            .expect("valid HostStartRequest"),
            HostStartExtra {
                builtins: Some(Box::new(move |builtins: &mut Builtins| {
                    builtins.register("test/db-consumer", move |_: &serde_json::Value| {
                        Ok(DependentBuiltinPlugin {
                            loads: loads_for_builtin.clone(),
                        })
                    });
                })),
            },
        )
        .await
        .expect("start_host_with_extra");

    let host_handle = host_id.host;
    let local_ch_id = host_id.local_channel.expect("localChannel returned");

    // Mount a real in-process peer kernel on `local_ch_id` to complete the protocol v5 greeting!
    let peer_channel = dispatcher
        .registry()
        .take_raw_channel(owner, local_ch_id)
        .expect("take local channel for in-process peer session");
    let peer_root = Ctx::root_with(tokio::runtime::Handle::current());
    peer_root
        .provide(LocalId(PeerId::new("ext").unwrap()))
        .unwrap();
    let catalog: Arc<dyn PluginCatalog> = Arc::new(StaticCatalog::new());
    peer_root
        .provide_at(rutis_bridge::catalog_key(), catalog)
        .unwrap();
    let _peer_session = peer_root.plugin(Session::new(peer_channel));

    // host.waitReady now completes immediately once the peer greeted!
    dispatcher
        .call(
            owner,
            host_handle,
            "host.waitReady",
            r#"{"timeoutMs":3000}"#,
            None,
        )
        .await
        .expect("host.waitReady");

    // Subscribe to host.watch before registering `"db"` so we observe live lifecycle events.
    let abort_res: serde_json::Value = serde_json::from_str(
        &dispatcher
            .call(owner, HandleId::GLOBAL, "abort.create", "{}", None)
            .await
            .unwrap(),
    )
    .unwrap();
    let watch_abort: HandleId = serde_json::from_value(abort_res["abort"].clone()).unwrap();
    let mut watch_stream = dispatcher.stream(
        owner,
        host_handle,
        "host.watch",
        r#"{"loader":true,"services":true,"fibers":true}"#,
        Some(watch_abort),
    );

    // Before `"db"` is provided, row `"consumer"` (`inject: ["db"]`) must be waiting (0 loads).
    assert_eq!(consumer_loads.load(Ordering::SeqCst), 0);
    let status_before: serde_json::Value = serde_json::from_str(
        &dispatcher
            .call(owner, host_handle, "host.status", "{}", None)
            .await
            .expect("host.status"),
    )
    .unwrap();
    let consumer_row = status_before["rows"]
        .as_array()
        .unwrap()
        .iter()
        .find(|r| r["id"] == "consumer")
        .expect("consumer row present");
    assert_eq!(consumer_row["state"], "pending");

    // Register fast native service `"db"` directly onto ManagedHost (`Ctx::provide_at(host_key("db"))`).
    let managed = dispatcher
        .registry()
        .get_host(owner, host_handle)
        .expect("managed host");
    managed
        .register_fast_service(
            "db",
            Some(vec!["get".into()]),
            Arc::new(|method, payload| match method {
                "get" => {
                    let mut out = b"v1:".to_vec();
                    out.extend_from_slice(payload);
                    Ok(out)
                }
                other => Err(format!("unknown method {other}")),
            }),
        )
        .expect("register_fast_service v1");

    // Wait briefly for `consumer` fiber to transition from Pending -> Active!
    for _ in 0..100 {
        if consumer_loads.load(Ordering::SeqCst) == 1 {
            break;
        }
        tokio::time::sleep(Duration::from_millis(10)).await;
    }
    assert_eq!(
        consumer_loads.load(Ordering::SeqCst),
        1,
        "consumer row with inject:[\"db\"] must activate when fast native service is provided"
    );

    // 1) Fast binary call hits `"db"` directly.
    let fast_out = managed
        .call_fast_service("db", "get", b"user:42")
        .expect("fast call v1");
    assert_eq!(fast_out, b"v1:user:42");

    // 2) JSON control-plane `host.call` ALSO sees and invokes `"db"`!
    let json_call_raw = dispatcher
        .call(
            owner,
            host_handle,
            "host.call",
            r#"{"service":"db","method":"get","args":["hello"]}"#,
            None,
        )
        .await
        .expect("host.call on fast service");
    let json_call: serde_json::Value = serde_json::from_str(&json_call_raw).unwrap();
    assert_eq!(json_call["result"], "v1:\"hello\"");

    // 3) Rust kernel `call_service` on `managed.root()` ALSO invokes `"db"`!
    assert!(managed.root().get_at(&host_key("db")).is_some());
    let rust_res: String = call_service(&managed.root(), "db", "get", ("rust",))
        .await
        .expect("Rust call_service on fast service");
    assert_eq!(rust_res, "v1:\"rust\"");

    // 4) Hot-replace `"db"` with v2: `consumer` reloads (loads becomes 2) and v2 answers!
    managed
        .register_fast_service(
            "db",
            Some(vec!["get".into()]),
            Arc::new(|method, payload| match method {
                "get" => {
                    let mut out = b"v2:".to_vec();
                    out.extend_from_slice(payload);
                    Ok(out)
                }
                other => Err(format!("unknown method {other}")),
            }),
        )
        .expect("register_fast_service v2");

    for _ in 0..100 {
        if consumer_loads.load(Ordering::SeqCst) == 2 {
            break;
        }
        tokio::time::sleep(Duration::from_millis(10)).await;
    }
    assert_eq!(consumer_loads.load(Ordering::SeqCst), 2);
    assert_eq!(
        managed.call_fast_service("db", "get", b"k").unwrap(),
        b"v2:k"
    );

    // 5) Withdraw `"db"`: `consumer` returns to `pending`!
    assert!(managed.unregister_fast_service("db").unwrap());
    for _ in 0..100 {
        let st: serde_json::Value = serde_json::from_str(
            &dispatcher
                .call(owner, host_handle, "host.status", "{}", None)
                .await
                .unwrap(),
        )
        .unwrap();
        let row = st["rows"]
            .as_array()
            .unwrap()
            .iter()
            .find(|r| r["id"] == "consumer")
            .unwrap();
        if row["state"] == "pending" {
            break;
        }
        tokio::time::sleep(Duration::from_millis(10)).await;
    }

    // 6) Imperative `host.edit`, `host.entries`, `host.check`, `host.diagnostics` work without disk files.
    dispatcher
        .call(
            owner,
            host_handle,
            "host.edit",
            r#"{"action":"set_disabled","id":"consumer","disabled":true}"#,
            None,
        )
        .await
        .expect("host.edit set_disabled");

    let entries_res: serde_json::Value = serde_json::from_str(
        &dispatcher
            .call(
                owner,
                host_handle,
                "host.entries",
                r#"{"id":"consumer"}"#,
                None,
            )
            .await
            .expect("host.entries"),
    )
    .unwrap();
    assert_eq!(entries_res["entries"][0]["status"], "disabled");

    let check_res: serde_json::Value = serde_json::from_str(
        &dispatcher
            .call(
                owner,
                host_handle,
                "host.check",
                r#"{"rows":[{"id":"c2","name":"test/db-consumer"}]}"#,
                None,
            )
            .await
            .expect("host.check"),
    )
    .unwrap();
    assert_eq!(check_res["rows"][0]["id"], "c2");

    let diag_res: serde_json::Value = serde_json::from_str(
        &dispatcher
            .call(
                owner,
                host_handle,
                "host.diagnostics",
                r#"{"includeObservability":true}"#,
                None,
            )
            .await
            .expect("host.diagnostics"),
    )
    .unwrap();
    assert_eq!(diag_res["shuttingDown"], false);
    assert_eq!(diag_res["observability"]["mode"], "metrics");

    // 7) Cancel watch stream -> drains Event frames and terminates with exactly one Cancelled End frame.
    dispatcher
        .call(owner, watch_abort, "abort.cancel", "{}", None)
        .await
        .expect("cancel watch");
    let mut saw_event = false;
    let mut end_outcome = None;
    let mut expected_seq = 0u64;
    while let Some(frame) = watch_stream.next().await {
        match frame {
            StreamFrame::Event { seq, .. } => {
                assert_eq!(seq, expected_seq);
                expected_seq += 1;
                saw_event = true;
            }
            StreamFrame::End { seq, outcome, .. } => {
                assert_eq!(seq, expected_seq);
                end_outcome = Some(outcome);
                break;
            }
        }
    }
    assert!(saw_event, "host.watch must emit lifecycle events");
    assert_eq!(end_outcome, Some(Outcome::Cancelled));
    assert!(watch_stream.next().await.is_none());

    // 8) Shut down peer & ManagedHost cleanly.
    let _ = peer_root
        .shutdown_with_timeout(Duration::from_secs(2))
        .await;
    let shutdown_res: serde_json::Value = serde_json::from_str(
        &dispatcher
            .call(
                owner,
                host_handle,
                "host.shutdown",
                r#"{"deadlineMs":3000}"#,
                None,
            )
            .await
            .expect("host.shutdown"),
    )
    .unwrap();
    assert_eq!(shutdown_res["clean"], true);
}

#[cfg(unix)]
fn process_alive(pid: u32) -> bool {
    extern "C" {
        fn kill(pid: i32, sig: i32) -> i32;
    }
    // SAFETY: signal 0 only checks process existence without delivering a signal.
    unsafe { kill(pid as i32, 0) == 0 }
}

fn find_program(names: &[&str]) -> Option<std::path::PathBuf> {
    let path_var = std::env::var_os("PATH")?;
    for name in names {
        for dir in std::env::split_paths(&path_var) {
            let candidate = dir.join(name);
            if candidate.is_file() {
                return Some(candidate);
            }
        }
    }
    None
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn drop_host_handle_without_shutdown_terminates_runtime_processes() {
    let Some(bun_bin) = find_program(&["bun", "bun.exe"]) else {
        return;
    };
    let repo_root = std::path::Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("../..")
        .canonicalize()
        .expect("repo root");
    let bun_runtime = repo_root.join("bun/rutis-bun");
    let tmp = std::env::temp_dir().join(format!("rutis-ops-drop-test-{}", std::process::id()));
    let _ = std::fs::create_dir_all(&tmp);

    let dispatcher = Dispatcher::new();
    let owner = Owner::DEFAULT;
    let started = dispatcher
        .start_host_with_extra(
            owner,
            serde_json::from_value(json!({
                "config": {
                    "id": "ops-drop-reap",
                    "runtimes": {
                        "bun": {
                            "project": tmp.to_string_lossy(),
                            "runtime": bun_runtime.to_string_lossy(),
                            "program": bun_bin.to_string_lossy(),
                        }
                    }
                }
            }))
            .expect("HostStartRequest"),
            HostStartExtra::default(),
        )
        .await
        .expect("start host with bun runtime");
    let host_handle = started.host;

    dispatcher
        .call(
            owner,
            host_handle,
            "host.waitReady",
            r#"{"timeoutMs":15000}"#,
            None,
        )
        .await
        .expect("host.waitReady");

    let status_val: serde_json::Value = serde_json::from_str(
        &dispatcher
            .call(owner, host_handle, "host.status", "{}", None)
            .await
            .expect("host.status"),
    )
    .unwrap();
    let pid = status_val["runtimes"]
        .as_array()
        .expect("runtimes array")
        .iter()
        .find(|rt| rt["name"] == "bun")
        .and_then(|rt| rt["pid"].as_u64())
        .expect("live bun runtime pid") as u32;

    #[cfg(unix)]
    assert!(
        process_alive(pid),
        "bun runtime pid {pid} should be running before drop"
    );

    // Drop host handle WITHOUT calling host.shutdown: Drop must shut down and reap the subprocess.
    let dropped = dispatcher.registry().drop_handle(owner, host_handle);
    drop(dropped);

    #[cfg(unix)]
    assert!(
        !process_alive(pid),
        "bun runtime pid {pid} must exit when host handle is dropped without shutdown"
    );

    let _ = std::fs::remove_dir_all(&tmp);
}
