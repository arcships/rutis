use std::ffi::{c_char, c_void, CStr, CString};
use std::ptr;
use std::sync::atomic::{AtomicUsize, Ordering};

use rutis_ffi::{
    rutis_abi_version, rutis_abort, rutis_bytes_alloc, rutis_bytes_alloc_into, rutis_bytes_free,
    rutis_bytes_free_ptr, rutis_call, rutis_channel_recv, rutis_channel_recv_batch,
    rutis_channel_recv_into, rutis_channel_send, rutis_channel_send_batch,
    rutis_channel_try_recv_batch, rutis_drop, rutis_error_code, rutis_error_free, rutis_error_json,
    rutis_error_message, rutis_fast_bail_into, rutis_fast_emit, rutis_fast_off, rutis_fast_on_sync,
    rutis_fast_service_call_into, rutis_fast_service_register, rutis_fast_service_unregister,
    rutis_free_string, rutis_handle_finalizer, rutis_manifest_json, rutis_stream,
    rutis_stream_free, rutis_stream_next, rutis_stream_open, RutisBytes, RutisError,
    RUTIS_FAST_NO_RESULT, RUTIS_FAST_OK,
};
use rutis_ops::channel::{pack_batch, unpack_batch};
use rutis_ops::envelope::codes;

unsafe fn take_c_string(ptr: *mut c_char) -> String {
    assert!(!ptr.is_null(), "expected non-null C string");
    let text = unsafe { CStr::from_ptr(ptr) }
        .to_str()
        .expect("valid UTF-8 C string")
        .to_owned();
    unsafe { rutis_free_string(ptr) };
    text
}

unsafe fn call_json(handle: u64, op: &str, params: &str) -> serde_json::Value {
    let c_op = CString::new(op).unwrap();
    let c_params = CString::new(params).unwrap();
    let mut err: *mut RutisError = ptr::null_mut();
    let raw = unsafe { rutis_call(handle, c_op.as_ptr(), c_params.as_ptr(), &mut err) };
    if !err.is_null() {
        let msg = unsafe { CStr::from_ptr(rutis_error_message(err)) }.to_string_lossy();
        let code = unsafe { rutis_error_code(err) };
        panic!("rutis_call({op}) failed with code {code}: {msg}");
    }
    let text = unsafe { take_c_string(raw) };
    serde_json::from_str(&text).expect("valid JSON response")
}

#[test]
fn abi_version_manifest_and_system_ping_roundtrip() {
    assert_eq!(rutis_abi_version(), 1);

    let manifest_str = unsafe { take_c_string(rutis_manifest_json()) };
    let manifest: serde_json::Value = serde_json::from_str(&manifest_str).expect("manifest JSON");
    assert_eq!(manifest["abi_version"], 1);
    let digest = manifest["digest"].as_str().expect("digest string");
    assert_eq!(digest.len(), 64);

    let pong = unsafe { call_json(0, "system.ping", "{}") };
    assert_eq!(pong["abiVersion"], 1);
    assert_eq!(pong["manifestDigest"], digest);

    // Pointer-based RutisBytes helpers work without 24-byte struct-by-value ABI and are idempotent.
    unsafe {
        rutis_bytes_alloc_into(16, ptr::null_mut());
        rutis_bytes_free_ptr(ptr::null_mut());
        let mut slot = RutisBytes::EMPTY;
        rutis_bytes_alloc_into(16, &mut slot);
        assert!(!slot.ptr.is_null());
        assert_eq!(slot.len, 16);
        assert!(slot.cap >= 16);
        rutis_bytes_free_ptr(&mut slot);
        assert!(slot.ptr.is_null());
        assert_eq!(slot.len, 0);
        rutis_bytes_free_ptr(&mut slot);
    }
}

#[test]
fn error_reporting_is_per_call_and_thread_safe_across_concurrent_callers() {
    let mut threads = Vec::new();
    for idx in 0..8usize {
        threads.push(std::thread::spawn(move || unsafe {
            for round in 0..25usize {
                let mut err: *mut RutisError = ptr::null_mut();
                match (idx + round) % 4 {
                    0 => {
                        let params = CString::new("{}").unwrap();
                        let out = rutis_call(0, ptr::null(), params.as_ptr(), &mut err);
                        assert!(out.is_null());
                        assert!(!err.is_null());
                        assert_eq!(rutis_error_code(err), codes::INVALID_PARAMS);
                    }
                    1 => {
                        let op = CString::new("unknown.op").unwrap();
                        let params = CString::new("{}").unwrap();
                        let out = rutis_call(0, op.as_ptr(), params.as_ptr(), &mut err);
                        assert!(out.is_null());
                        assert!(!err.is_null());
                        assert_eq!(rutis_error_code(err), codes::INVALID_OP);
                    }
                    2 => {
                        let op = CString::new("system.ping").unwrap();
                        let params = CString::new("{\"bad\":1}").unwrap();
                        let out = rutis_call(0, op.as_ptr(), params.as_ptr(), &mut err);
                        assert!(out.is_null());
                        assert!(!err.is_null());
                        assert_eq!(rutis_error_code(err), codes::INVALID_PARAMS);
                    }
                    _ => {
                        let op = CString::new("host.status").unwrap();
                        let params = CString::new("{}").unwrap();
                        let out = rutis_call(999_999, op.as_ptr(), params.as_ptr(), &mut err);
                        assert!(out.is_null());
                        assert!(!err.is_null());
                        assert_eq!(rutis_error_code(err), codes::INVALID_HANDLE);
                    }
                }
                let env_json = CStr::from_ptr(rutis_error_json(err))
                    .to_str()
                    .expect("error json utf8");
                let env: serde_json::Value = serde_json::from_str(env_json).unwrap();
                assert_eq!(env["code"].as_u64().unwrap() as u32, rutis_error_code(err));
                rutis_error_free(err);
            }
        }));
    }
    for handle in threads {
        handle.join().expect("concurrent error thread");
    }
}

#[test]
fn channel_c_abi_batch_recv_into_and_shm_roundtrip() {
    #[cfg(unix)]
    let pair = unsafe { call_json(0, "channel.shmPair", r#"{"ringCapacity":65536}"#) };
    #[cfg(not(unix))]
    let pair = unsafe { call_json(0, "channel.memoryPair", "{}") };

    let left: u64 = pair["left"].as_str().unwrap().parse().unwrap();
    let right: u64 = pair["right"].as_str().unwrap().parse().unwrap();

    unsafe {
        // Non-blocking batch drain on empty channel returns status 0 and len 0.
        let mut out_packed = RutisBytes::EMPTY;
        let mut err: *mut RutisError = ptr::null_mut();
        let rc = rutis_channel_try_recv_batch(right, 64, 65536, &mut out_packed, &mut err);
        assert_eq!(rc, 0);
        assert!(err.is_null());
        assert_eq!(out_packed.len, 0);

        // Single send + recv_into with BUFFER_TOO_SMALL check and zero-loss retry.
        let frame = b"hello-binary-channel";
        assert_eq!(
            rutis_channel_send(left, frame.as_ptr(), frame.len(), &mut err),
            0
        );
        let mut small = [0u8; 4];
        let mut needed = 0usize;
        let rc = rutis_channel_recv_into(
            right,
            200,
            small.as_mut_ptr(),
            small.len(),
            &mut needed,
            &mut err,
        );
        assert_eq!(rc, -1);
        assert_eq!(needed, frame.len());
        assert_eq!(rutis_error_code(err), codes::BUFFER_TOO_SMALL);
        rutis_error_free(err);
        err = ptr::null_mut();

        let mut exact = vec![0u8; needed];
        let mut got = 0usize;
        let rc = rutis_channel_recv_into(
            right,
            200,
            exact.as_mut_ptr(),
            exact.len(),
            &mut got,
            &mut err,
        );
        assert_eq!(rc, 0);
        assert!(err.is_null());
        assert_eq!(got, frame.len());
        assert_eq!(&exact[..got], frame);

        // Batch send + batch recv in [u32_le len][bytes]... wire layout.
        let batch_in = [b"f1".as_slice(), b"frame-two".as_slice(), b"f3".as_slice()];
        let packed = pack_batch(&batch_in);
        let mut sent_count = 0usize;
        let rc = rutis_channel_send_batch(
            left,
            packed.as_ptr(),
            packed.len(),
            &mut sent_count,
            &mut err,
        );
        assert_eq!(rc, 0);
        assert_eq!(sent_count, 3);

        let mut recv_packed = RutisBytes::EMPTY;
        let rc = rutis_channel_recv_batch(right, 500, 64, 65536, &mut recv_packed, &mut err);
        assert_eq!(rc, 0);
        assert!(err.is_null());
        let slice = std::slice::from_raw_parts(recv_packed.ptr, recv_packed.len);
        let unpacked = unpack_batch(slice).unwrap();
        assert_eq!(unpacked, batch_in);
        rutis_bytes_free(recv_packed);

        // Clean close returns EOF status 1.
        let _ = call_json(left, "channel.close", r#"{"kind":"done"}"#);
        let mut eof_frame = RutisBytes::EMPTY;
        let rc = rutis_channel_recv(right, 200, &mut eof_frame, &mut err);
        assert_eq!(rc, 1);
        assert!(err.is_null());

        rutis_drop(left);
        rutis_drop(right);
    }
}

struct ReentrantState {
    host: u64,
    listener_id: u64,
    emitted_hits: AtomicUsize,
}

extern "C" fn on_emit_counter(
    _payload: *const u8,
    _payload_len: usize,
    userdata: *mut c_void,
    _out_result: *mut RutisBytes,
) -> i32 {
    let state = unsafe { &*(userdata as *const ReentrantState) };
    state.emitted_hits.fetch_add(1, Ordering::SeqCst);
    RUTIS_FAST_NO_RESULT
}

extern "C" fn on_bail_reentrant(
    payload: *const u8,
    payload_len: usize,
    userdata: *mut c_void,
    out_result: *mut RutisBytes,
) -> i32 {
    let state = unsafe { &*(userdata as *const ReentrantState) };
    let input = unsafe { std::slice::from_raw_parts(payload, payload_len) };
    unsafe {
        let ev = CString::new("audit/log").unwrap();
        let mut err: *mut RutisError = ptr::null_mut();
        assert_eq!(
            rutis_fast_emit(
                state.host,
                ev.as_ptr(),
                input.as_ptr(),
                input.len(),
                &mut err
            ),
            0
        );
        // Self-unregister reentrantly while inside callback.
        assert_eq!(rutis_fast_off(state.host, state.listener_id, &mut err), 0);

        let buf = rutis_bytes_alloc(input.len() + 3);
        let dst = std::slice::from_raw_parts_mut(buf.ptr, buf.len);
        dst[..3].copy_from_slice(b"ok:");
        dst[3..].copy_from_slice(input);
        *out_result = buf;
    }
    RUTIS_FAST_OK
}

extern "C" fn fast_kv_service(
    method: *const c_char,
    method_len: usize,
    payload: *const u8,
    payload_len: usize,
    _userdata: *mut c_void,
    out_result: *mut RutisBytes,
) -> i32 {
    let method_bytes = unsafe { std::slice::from_raw_parts(method as *const u8, method_len) };
    let input = unsafe { std::slice::from_raw_parts(payload, payload_len) };
    if method_bytes != b"echo" {
        return -1;
    }
    let buf = rutis_bytes_alloc(input.len() + 3);
    unsafe {
        let dst = std::slice::from_raw_parts_mut(buf.ptr, buf.len);
        dst[..3].copy_from_slice(b"kv:");
        dst[3..].copy_from_slice(input);
        *out_result = buf;
    }
    RUTIS_FAST_OK
}

#[test]
fn fast_host_event_bus_and_service_bridge_unify_with_host_control_plane() {
    unsafe {
        let started = call_json(0, "host.start", r#"{"config":{"id":"c-host"}}"#);
        let host: u64 = started["host"].as_str().unwrap().parse().unwrap();

        let mut state = Box::new(ReentrantState {
            host,
            listener_id: 0,
            emitted_hits: AtomicUsize::new(0),
        });
        let state_ptr = (&mut *state as *mut ReentrantState).cast::<c_void>();

        let mut err: *mut RutisError = ptr::null_mut();
        let audit_ev = CString::new("audit/log").unwrap();
        let audit_id = rutis_fast_on_sync(
            host,
            audit_ev.as_ptr(),
            Some(on_emit_counter),
            state_ptr,
            &mut err,
        );
        assert!(audit_id >= 1);

        let bail_ev = CString::new("auth/check").unwrap();
        let bail_id = rutis_fast_on_sync(
            host,
            bail_ev.as_ptr(),
            Some(on_bail_reentrant),
            state_ptr,
            &mut err,
        );
        assert!(bail_id > audit_id);
        state.listener_id = bail_id;

        let mut out_buf = [0u8; 64];
        let mut out_len = 0usize;
        let rc = rutis_fast_bail_into(
            host,
            bail_ev.as_ptr(),
            b"token".as_ptr(),
            5,
            out_buf.as_mut_ptr(),
            out_buf.len(),
            &mut out_len,
            &mut err,
        );
        assert_eq!(rc, 0);
        assert_eq!(&out_buf[..out_len], b"ok:token");

        // Wait briefly for the background emit task on the shared runtime to complete.
        for _ in 0..50 {
            if state.emitted_hits.load(Ordering::SeqCst) == 1 {
                break;
            }
            std::thread::sleep(std::time::Duration::from_millis(5));
        }
        assert_eq!(state.emitted_hits.load(Ordering::SeqCst), 1);

        // Because on_bail_reentrant unregistered itself, a second bail returns 1 (no result).
        let rc = rutis_fast_bail_into(
            host,
            bail_ev.as_ptr(),
            b"token".as_ptr(),
            5,
            out_buf.as_mut_ptr(),
            out_buf.len(),
            &mut out_len,
            &mut err,
        );
        assert_eq!(rc, 1);

        // Register fast native service `"kv"` and verify BOTH fast binary call AND JSON `host.call`!
        let svc_name = CString::new("kv").unwrap();
        let method_name = CString::new("echo").unwrap();
        assert_eq!(
            rutis_fast_service_register(
                host,
                svc_name.as_ptr(),
                Some(fast_kv_service),
                ptr::null_mut(),
                &mut err
            ),
            0
        );

        let status = call_json(host, "host.status", "{}");
        assert!(
            status["services"]
                .as_array()
                .unwrap()
                .iter()
                .any(|s| s["name"] == "kv"),
            "fast native service must be visible in host.status"
        );

        // BUFFER_TOO_SMALL check on fast service call.
        let mut tiny = [0u8; 2];
        let mut needed = 0usize;
        let rc = rutis_fast_service_call_into(
            host,
            svc_name.as_ptr(),
            method_name.as_ptr(),
            b"ping".as_ptr(),
            4,
            tiny.as_mut_ptr(),
            tiny.len(),
            &mut needed,
            &mut err,
        );
        assert_eq!(rc, -1);
        assert_eq!(needed, 7);
        assert_eq!(rutis_error_code(err), codes::BUFFER_TOO_SMALL);
        rutis_error_free(err);
        err = ptr::null_mut();

        let rc = rutis_fast_service_call_into(
            host,
            svc_name.as_ptr(),
            method_name.as_ptr(),
            b"ping".as_ptr(),
            4,
            out_buf.as_mut_ptr(),
            out_buf.len(),
            &mut out_len,
            &mut err,
        );
        assert_eq!(rc, 0);
        assert_eq!(&out_buf[..out_len], b"kv:ping");

        let rpc_res = call_json(
            host,
            "host.call",
            r#"{"service":"kv","method":"echo","args":["json-arg"]}"#,
        );
        assert_eq!(rpc_res["result"], "kv:\"json-arg\"");

        assert_eq!(
            rutis_fast_service_unregister(host, svc_name.as_ptr(), &mut err),
            0
        );
        let rc = rutis_fast_service_call_into(
            host,
            svc_name.as_ptr(),
            method_name.as_ptr(),
            b"ping".as_ptr(),
            4,
            out_buf.as_mut_ptr(),
            out_buf.len(),
            &mut out_len,
            &mut err,
        );
        assert_eq!(rc, -1);
        assert_eq!(rutis_error_code(err), codes::SERVICE_NOT_FOUND);
        rutis_error_free(err);

        let shutdown = call_json(host, "host.shutdown", r#"{"deadlineMs":2000}"#);
        assert_eq!(shutdown["clean"], true);

        let finalizer = rutis_handle_finalizer();
        finalizer(host as usize as *mut c_void);
    }
}

extern "C" fn collect_stream_frame(frame_json: *const c_char, userdata: *mut c_void) {
    let vec = unsafe { &mut *(userdata as *mut Vec<serde_json::Value>) };
    let text = unsafe { CStr::from_ptr(frame_json) }.to_str().unwrap();
    vec.push(serde_json::from_str(text).unwrap());
}

#[test]
fn stream_c_abi_delivers_watch_events_and_single_terminal_end_frame() {
    unsafe {
        let started = call_json(0, "host.start", r#"{"config":{"id":"watch-host"}}"#);
        let host: u64 = started["host"].as_str().unwrap().parse().unwrap();

        // Pull-mode stream via rutis_stream_open + rutis_stream_next.
        let watch_op = CString::new("host.watch").unwrap();
        let watch_params = CString::new(r#"{"loader":true}"#).unwrap();
        let mut err: *mut RutisError = ptr::null_mut();
        let stream = rutis_stream_open(host, watch_op.as_ptr(), watch_params.as_ptr(), &mut err);
        assert!(!stream.is_null());
        assert!(err.is_null());

        let _ = call_json(host, "host.reconcile", r#"{"rows":[]}"#);
        let frame_ptr = rutis_stream_next(stream, 1000, &mut err);
        assert!(!frame_ptr.is_null());
        let first_frame: serde_json::Value =
            serde_json::from_str(&take_c_string(frame_ptr)).unwrap();
        assert_eq!(first_frame["type"], "event");
        assert_eq!(first_frame["seq"], 0);
        rutis_stream_free(stream);

        // Push-mode stream via rutis_stream + rutis_abort from background thread.
        let abort_obj = call_json(0, "abort.create", "{}");
        let abort_id: u64 = abort_obj["abort"].as_str().unwrap().parse().unwrap();
        let host_for_bg = host;
        let bg = std::thread::spawn(move || {
            std::thread::sleep(std::time::Duration::from_millis(30));
            let _ = call_json(host_for_bg, "host.reconcile", r#"{"rows":[]}"#);
            std::thread::sleep(std::time::Duration::from_millis(30));
            rutis_abort(abort_id);
        });

        let push_params =
            CString::new(format!(r#"{{"loader":true,"__abort":"{abort_id}"}}"#)).unwrap();
        let mut frames: Vec<serde_json::Value> = Vec::new();
        let rc = rutis_stream(
            host,
            watch_op.as_ptr(),
            push_params.as_ptr(),
            collect_stream_frame,
            (&mut frames as *mut Vec<serde_json::Value>).cast::<c_void>(),
            &mut err,
        );
        bg.join().unwrap();
        assert_eq!(rc, 0);
        assert!(err.is_null());
        assert!(frames.len() >= 2);
        assert_eq!(frames.first().unwrap()["type"], "event");
        let last = frames.last().unwrap();
        assert_eq!(last["type"], "end");
        assert_eq!(last["outcome"], "cancelled");

        let _ = call_json(host, "host.shutdown", r#"{"deadlineMs":2000}"#);
        rutis_drop(host);
    }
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

#[test]
fn rutis_drop_without_shutdown_terminates_runtime_processes() {
    let Some(bun_bin) = find_program(&["bun", "bun.exe"]) else {
        return;
    };
    let repo_root = std::path::Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("../..")
        .canonicalize()
        .expect("repo root");
    let bun_runtime = repo_root.join("bun/rutis-bun");
    let tmp = std::env::temp_dir().join(format!("rutis-ffi-drop-test-{}", std::process::id()));
    let _ = std::fs::create_dir_all(&tmp);

    let req = serde_json::json!({
        "config": {
            "id": "ffi-drop-reap",
            "runtimes": {
                "bun": {
                    "project": tmp.to_string_lossy(),
                    "runtime": bun_runtime.to_string_lossy(),
                    "program": bun_bin.to_string_lossy(),
                }
            }
        }
    })
    .to_string();

    unsafe {
        let started = call_json(0, "host.start", &req);
        let host: u64 = started["host"].as_str().unwrap().parse().unwrap();
        let _ = call_json(host, "host.waitReady", r#"{"timeoutMs":15000}"#);

        let status = call_json(host, "host.status", "{}");
        let pid = status["runtimes"]
            .as_array()
            .expect("runtimes array")
            .iter()
            .find(|rt| rt["name"] == "bun")
            .and_then(|rt| rt["pid"].as_u64())
            .expect("live bun runtime pid") as u32;

        #[cfg(unix)]
        assert!(
            process_alive(pid),
            "bun runtime pid {pid} should be running before rutis_drop"
        );

        // Release handle directly via rutis_drop without calling host.shutdown.
        rutis_drop(host);

        #[cfg(unix)]
        assert!(
            !process_alive(pid),
            "bun runtime pid {pid} must exit after rutis_drop without host.shutdown"
        );
    }

    let _ = std::fs::remove_dir_all(&tmp);
}
