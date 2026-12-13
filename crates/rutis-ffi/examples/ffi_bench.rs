//! Release micro-benchmarks for the unified `rutis-ops` + `rutis-ffi` C ABI.
//! Run: `cargo run --release -p rutis-ffi --example ffi_bench`

use std::ffi::{c_char, c_void, CStr, CString};
use std::hint::black_box;
use std::ptr;
use std::time::Instant;

use rutis_ffi::{
    rutis_abi_version, rutis_bytes_alloc, rutis_call, rutis_channel_recv_into, rutis_channel_send,
    rutis_drop, rutis_error_code, rutis_error_free, rutis_error_message, rutis_fast_bail_into,
    rutis_fast_off, rutis_fast_on_sync, rutis_fast_service_call_into, rutis_fast_service_register,
    rutis_fast_service_unregister, rutis_free_string, RutisBytes, RutisError, RUTIS_FAST_OK,
};
#[cfg(unix)]
use rutis_ffi::{rutis_bytes_free, rutis_channel_recv_batch, rutis_channel_send_batch};
#[cfg(unix)]
use rutis_ops::channel::pack_batch;

const RUNS: usize = 5;
#[cfg(unix)]
const BATCH_FRAMES: usize = 64;
const TIMEOUT_MS: u64 = 1_000;

struct BenchResult {
    name: &'static str,
    ns_per_unit: f64,
    units_per_sec: f64,
    unit: &'static str,
}

fn measure(
    name: &'static str,
    warmup: usize,
    iters: usize,
    units_per_iter: usize,
    unit: &'static str,
    mut f: impl FnMut(),
) -> BenchResult {
    for _ in 0..warmup {
        f();
    }
    let mut samples = [0u128; RUNS];
    for slot in &mut samples {
        let start = Instant::now();
        for _ in 0..iters {
            f();
        }
        *slot = start.elapsed().as_nanos();
    }
    samples.sort_unstable();
    let ns_per_unit = samples[RUNS / 2] as f64 / (iters * units_per_iter) as f64;
    BenchResult {
        name,
        ns_per_unit,
        units_per_sec: 1e9 / ns_per_unit,
        unit,
    }
}

fn print_row(r: &BenchResult) {
    println!(
        "{:<46} {:>8.1} ns/{:<5} {:>7.3} us/{:<5} {:>11.0} {}/s",
        r.name,
        r.ns_per_unit,
        r.unit,
        r.ns_per_unit / 1e3,
        r.unit,
        r.units_per_sec,
        r.unit,
    );
}

unsafe fn call_json(handle: u64, op: &str, params: &str) -> serde_json::Value {
    let (c_op, c_params) = (CString::new(op).unwrap(), CString::new(params).unwrap());
    let mut err: *mut RutisError = ptr::null_mut();
    let raw = unsafe { rutis_call(handle, c_op.as_ptr(), c_params.as_ptr(), &mut err) };
    if !err.is_null() {
        let code = unsafe { rutis_error_code(err) };
        let msg = unsafe { CStr::from_ptr(rutis_error_message(err)) }
            .to_string_lossy()
            .into_owned();
        unsafe { rutis_error_free(err) };
        panic!("rutis_call({op}) failed ({code}): {msg}");
    }
    let text = unsafe { CStr::from_ptr(raw) }
        .to_str()
        .expect("UTF-8")
        .to_owned();
    unsafe { rutis_free_string(raw) };
    serde_json::from_str(&text).expect("JSON")
}

fn handle_of(val: &serde_json::Value, key: &str) -> u64 {
    val[key].as_str().expect("handle").parse().expect("u64")
}

extern "C" fn echo_event_cb(
    payload: *const u8,
    len: usize,
    _: *mut c_void,
    out: *mut RutisBytes,
) -> i32 {
    let buf = rutis_bytes_alloc(len);
    if len > 0 {
        unsafe { ptr::copy_nonoverlapping(payload, buf.ptr, len) };
    }
    unsafe { *out = buf };
    RUTIS_FAST_OK
}

extern "C" fn echo_service_cb(
    _: *const c_char,
    _: usize,
    payload: *const u8,
    len: usize,
    _: *mut c_void,
    out: *mut RutisBytes,
) -> i32 {
    let buf = rutis_bytes_alloc(len);
    if len > 0 {
        unsafe { ptr::copy_nonoverlapping(payload, buf.ptr, len) };
    }
    unsafe { *out = buf };
    RUTIS_FAST_OK
}

fn bench_channel_single(
    label: &'static str,
    create_op: &str,
    create_params: &str,
    payload_len: usize,
    warmup: usize,
    iters: usize,
) -> BenchResult {
    let pair = unsafe { call_json(0, create_op, create_params) };
    let (left, right) = (handle_of(&pair, "left"), handle_of(&pair, "right"));
    let payload = vec![0xA5u8; payload_len];
    let mut recv_buf = vec![0u8; payload_len];
    let res = measure(label, warmup, iters, 1, "op", || unsafe {
        let (mut err, mut out_len) = (ptr::null_mut(), 0usize);
        let src = black_box(payload.as_slice());
        assert_eq!(
            rutis_channel_send(left, src.as_ptr(), src.len(), &mut err),
            0
        );
        let rc = rutis_channel_recv_into(
            right,
            TIMEOUT_MS,
            recv_buf.as_mut_ptr(),
            recv_buf.len(),
            &mut out_len,
            &mut err,
        );
        assert!(rc == 0 && out_len == payload_len);
        black_box((out_len, recv_buf[0]));
    });
    rutis_drop(left);
    rutis_drop(right);
    res
}

fn main() {
    println!(
        "rutis-ffi micro-benchmarks (ABI v{}, median of {} runs)",
        rutis_abi_version(),
        RUNS
    );
    println!("{}", "-".repeat(102));

    let (op_ping, empty) = (
        CString::new("system.ping").unwrap(),
        CString::new("{}").unwrap(),
    );
    let r_ping = measure(
        "rutis_call(0, system.ping, {})",
        2_000,
        25_000,
        1,
        "op",
        || unsafe {
            let mut err = ptr::null_mut();
            let raw = rutis_call(
                0,
                black_box(op_ping.as_ptr()),
                black_box(empty.as_ptr()),
                &mut err,
            );
            assert!(!raw.is_null() && err.is_null());
            black_box(raw);
            rutis_free_string(raw);
        },
    );
    print_row(&r_ping);

    let r_mem_64 = bench_channel_single(
        "channel memoryPair send+recv_into (64B)",
        "channel.memoryPair",
        "{}",
        64,
        10_000,
        100_000,
    );
    print_row(&r_mem_64);

    let r_mem_4k = bench_channel_single(
        "channel memoryPair send+recv_into (4KiB)",
        "channel.memoryPair",
        "{}",
        4096,
        5_000,
        50_000,
    );
    print_row(&r_mem_4k);

    #[cfg(unix)]
    {
        let shm_params = r#"{"ringCapacity":262144}"#;
        let r_shm_64 = bench_channel_single(
            "channel shmPair send+recv_into (64B)",
            "channel.shmPair",
            shm_params,
            64,
            10_000,
            100_000,
        );
        print_row(&r_shm_64);

        let r_shm_4k = bench_channel_single(
            "channel shmPair send+recv_into (4KiB)",
            "channel.shmPair",
            shm_params,
            4096,
            2_000,
            50_000,
        );
        print_row(&r_shm_4k);

        let pair = unsafe { call_json(0, "channel.shmPair", shm_params) };
        let (left, right) = (handle_of(&pair, "left"), handle_of(&pair, "right"));
        let frame = [0x5Au8; 64];
        let packed = pack_batch(&[frame.as_slice(); BATCH_FRAMES]);
        let expected_len = packed.len();

        let r_shm_batch = measure(
            "channel shmPair batch 64x64B (per-frame)",
            2_000,
            20_000,
            BATCH_FRAMES,
            "frame",
            || unsafe {
                let (mut err, mut sent) = (ptr::null_mut(), 0usize);
                let src = black_box(packed.as_slice());
                let rc =
                    rutis_channel_send_batch(left, src.as_ptr(), src.len(), &mut sent, &mut err);
                assert!(rc == 0 && sent == BATCH_FRAMES);
                let mut out = RutisBytes::EMPTY;
                let rc = rutis_channel_recv_batch(
                    right,
                    TIMEOUT_MS,
                    BATCH_FRAMES,
                    65_536,
                    &mut out,
                    &mut err,
                );
                assert!(rc == 0 && out.len == expected_len);
                black_box(out.len);
                rutis_bytes_free(out);
            },
        );
        rutis_drop(left);
        rutis_drop(right);
        print_row(&r_shm_batch);

        let batch_ns = r_shm_batch.ns_per_unit * BATCH_FRAMES as f64;
        println!(
            "  -> batch (64 frames): {:.1} ns/batch ({:.3} us/batch), {:.2}x faster per frame than single 64B shmPair",
            batch_ns, batch_ns / 1e3, r_shm_64.ns_per_unit / r_shm_batch.ns_per_unit,
        );
    }

    let host = handle_of(
        &unsafe { call_json(0, "host.start", r#"{"config":{"id":"bench"}}"#) },
        "host",
    );
    let event_name = CString::new("bench/echo").unwrap();
    let svc_name = CString::new("bench").unwrap();
    let method_name = CString::new("echo").unwrap();
    let payload_64 = format!("\"{}\"", "a".repeat(62));
    assert_eq!(payload_64.len(), 64);
    let mut out_buf = [0u8; 256];

    unsafe {
        let mut err = ptr::null_mut();
        let lid = rutis_fast_on_sync(
            host,
            event_name.as_ptr(),
            Some(echo_event_cb),
            ptr::null_mut(),
            &mut err,
        );
        assert!(lid >= 1 && err.is_null());

        let r_bail = measure(
            "rutis_fast_bail_into (EventBus 64B)",
            10_000,
            100_000,
            1,
            "op",
            || {
                let (mut err, mut out_len) = (ptr::null_mut(), 0usize);
                let src = black_box(payload_64.as_bytes());
                let rc = rutis_fast_bail_into(
                    host,
                    event_name.as_ptr(),
                    src.as_ptr(),
                    src.len(),
                    out_buf.as_mut_ptr(),
                    out_buf.len(),
                    &mut out_len,
                    &mut err,
                );
                assert!(rc == 0 && out_len == 64);
                black_box((out_len, out_buf[0]));
            },
        );
        print_row(&r_bail);
        assert_eq!(rutis_fast_off(host, lid, &mut err), 0);

        assert_eq!(
            rutis_fast_service_register(
                host,
                svc_name.as_ptr(),
                Some(echo_service_cb),
                ptr::null_mut(),
                &mut err
            ),
            0,
        );

        let r_fast_svc = measure(
            "rutis_fast_service_call_into (64B)",
            10_000,
            100_000,
            1,
            "op",
            || {
                let (mut err, mut out_len) = (ptr::null_mut(), 0usize);
                let src = black_box(payload_64.as_bytes());
                let rc = rutis_fast_service_call_into(
                    host,
                    svc_name.as_ptr(),
                    method_name.as_ptr(),
                    src.as_ptr(),
                    src.len(),
                    out_buf.as_mut_ptr(),
                    out_buf.len(),
                    &mut out_len,
                    &mut err,
                );
                assert!(rc == 0 && out_len == 64);
                black_box((out_len, out_buf[0]));
            },
        );
        print_row(&r_fast_svc);

        let op_call = CString::new("host.call").unwrap();
        let rpc_params = CString::new(format!(
            r#"{{"service":"bench","method":"echo","args":[{payload_64}]}}"#
        ))
        .unwrap();
        assert_eq!(
            call_json(host, "host.call", rpc_params.to_str().unwrap())["result"],
            payload_64
        );

        let r_json_rpc = measure(
            "rutis_call(host, host.call) (same 64B svc)",
            2_000,
            25_000,
            1,
            "op",
            || {
                let mut err = ptr::null_mut();
                let raw = rutis_call(
                    host,
                    black_box(op_call.as_ptr()),
                    black_box(rpc_params.as_ptr()),
                    &mut err,
                );
                assert!(!raw.is_null() && err.is_null());
                black_box(raw);
                rutis_free_string(raw);
            },
        );
        print_row(&r_json_rpc);

        println!(
            "  -> rutis_fast_service_call_into is {:.2}x faster than JSON rutis_call(host, host.call)",
            r_json_rpc.ns_per_unit / r_fast_svc.ns_per_unit,
        );

        assert_eq!(
            rutis_fast_service_unregister(host, svc_name.as_ptr(), &mut err),
            0
        );
        let _ = call_json(host, "host.shutdown", r#"{"deadlineMs":2000}"#);
        rutis_drop(host);
    }
}
