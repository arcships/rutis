use std::ffi::{c_void, CStr};
use std::ptr;
use std::slice;
use std::sync::atomic::{AtomicUsize, Ordering};

use rutis_ffi::{
    rutis_bail_raw, rutis_bail_raw_into, rutis_buf_alloc, rutis_buf_free, rutis_emit_raw,
    rutis_last_error, rutis_off, rutis_on_sync, rutis_parallel_raw, rutis_runtime_free,
    rutis_runtime_new, rutis_serial_raw, rutis_service_call_raw, rutis_service_register_raw,
    rutis_service_unregister, RutisBuf, RUTIS_ERR_BUFFER_TOO_SMALL, RUTIS_ERR_INVALID,
    RUTIS_ERR_NULL, RUTIS_ERR_UTF8, RUTIS_NO_RESULT, RUTIS_OK,
};

extern "C" fn noop_listener(
    _payload: *const u8,
    _len: usize,
    user_data: *mut c_void,
    _out: *mut RutisBuf,
) -> i32 {
    if !user_data.is_null() {
        let count = unsafe { &*(user_data as *const AtomicUsize) };
        count.fetch_add(1, Ordering::Relaxed);
    }
    RUTIS_NO_RESULT
}

extern "C" fn echo_listener(
    payload: *const u8,
    len: usize,
    user_data: *mut c_void,
    out: *mut RutisBuf,
) -> i32 {
    if !user_data.is_null() {
        let count = unsafe { &*(user_data as *const AtomicUsize) };
        count.fetch_add(1, Ordering::Relaxed);
    }
    let buf = rutis_buf_alloc(len);
    if len > 0 {
        unsafe { ptr::copy_nonoverlapping(payload, buf.ptr, len) };
    }
    unsafe { *out = buf };
    RUTIS_OK
}

extern "C" fn add_service(
    method: *const u8,
    method_len: usize,
    args: *const u8,
    args_len: usize,
    _user_data: *mut c_void,
    out: *mut RutisBuf,
) -> i32 {
    let m = unsafe { std::str::from_utf8_unchecked(slice::from_raw_parts(method, method_len)) };
    if m != "echo" {
        return RUTIS_ERR_INVALID;
    }
    let buf = rutis_buf_alloc(args_len);
    if args_len > 0 {
        unsafe { ptr::copy_nonoverlapping(args, buf.ptr, args_len) };
    }
    unsafe { *out = buf };
    RUTIS_OK
}

#[test]
fn rejects_null_and_invalid_utf8_safely() {
    unsafe {
        assert_eq!(
            rutis_emit_raw(ptr::null_mut(), b"ev".as_ptr(), 2, ptr::null(), 0),
            RUTIS_ERR_NULL
        );
        assert!(!rutis_last_error().is_null());

        let rt = rutis_runtime_new();
        assert!(!rt.is_null());
        let bad = [0xFFu8, 0xFEu8];
        assert_eq!(
            rutis_emit_raw(rt, bad.as_ptr(), bad.len(), ptr::null(), 0),
            RUTIS_ERR_UTF8
        );
        let msg = CStr::from_ptr(rutis_last_error()).to_str().unwrap();
        assert!(msg.contains("UTF-8"));
        assert_eq!(rutis_off(rt, 999), RUTIS_ERR_INVALID);
        rutis_runtime_free(rt);
    }
}

#[test]
fn event_bus_fanout_bail_serial_parallel_emit_and_off() {
    unsafe {
        let rt = rutis_runtime_new();
        let hits = Box::new(AtomicUsize::new(0));
        let hits_ptr = (&*hits as *const AtomicUsize) as *mut c_void;
        let name = b"bench/ev";

        let mut ids = Vec::new();
        for _ in 0..99 {
            let id = rutis_on_sync(rt, name.as_ptr(), name.len(), Some(noop_listener), hits_ptr);
            assert!(id > 0);
            ids.push(id);
        }
        let last_id = rutis_on_sync(rt, name.as_ptr(), name.len(), Some(echo_listener), hits_ptr);
        assert!(last_id > 0);
        ids.push(last_id);

        let payload = b"hello-ffi";
        let mut out = RutisBuf::EMPTY;
        assert_eq!(
            rutis_bail_raw(
                rt,
                name.as_ptr(),
                name.len(),
                payload.as_ptr(),
                payload.len(),
                &mut out
            ),
            RUTIS_OK
        );
        assert_eq!(slice::from_raw_parts(out.ptr, out.len), payload);
        assert_eq!(hits.load(Ordering::Relaxed), 100);
        rutis_buf_free(out);

        // Caller-buffer path: too small then exact fit.
        let mut small = [0u8; 4];
        let mut written = 0usize;
        assert_eq!(
            rutis_bail_raw_into(
                rt,
                name.as_ptr(),
                name.len(),
                payload.as_ptr(),
                payload.len(),
                small.as_mut_ptr(),
                small.len(),
                &mut written
            ),
            RUTIS_ERR_BUFFER_TOO_SMALL
        );
        assert_eq!(written, payload.len());
        let mut exact = [0u8; 16];
        assert_eq!(
            rutis_bail_raw_into(
                rt,
                name.as_ptr(),
                name.len(),
                payload.as_ptr(),
                payload.len(),
                exact.as_mut_ptr(),
                exact.len(),
                &mut written
            ),
            RUTIS_OK
        );
        assert_eq!(&exact[..written], payload);

        let mut serial_out = RutisBuf::EMPTY;
        assert_eq!(
            rutis_serial_raw(
                rt,
                name.as_ptr(),
                name.len(),
                payload.as_ptr(),
                payload.len(),
                &mut serial_out
            ),
            RUTIS_OK
        );
        assert_eq!(
            slice::from_raw_parts(serial_out.ptr, serial_out.len),
            payload
        );
        rutis_buf_free(serial_out);

        assert_eq!(
            rutis_parallel_raw(
                rt,
                name.as_ptr(),
                name.len(),
                payload.as_ptr(),
                payload.len()
            ),
            RUTIS_OK
        );
        assert_eq!(
            rutis_emit_raw(
                rt,
                name.as_ptr(),
                name.len(),
                payload.as_ptr(),
                payload.len()
            ),
            RUTIS_OK
        );

        // Dispose returning listener -> bail returns RUTIS_NO_RESULT.
        assert_eq!(rutis_off(rt, last_id), RUTIS_OK);
        let mut none_out = RutisBuf::EMPTY;
        assert_eq!(
            rutis_bail_raw(
                rt,
                name.as_ptr(),
                name.len(),
                payload.as_ptr(),
                payload.len(),
                &mut none_out
            ),
            RUTIS_NO_RESULT
        );
        assert!(none_out.ptr.is_null());

        rutis_runtime_free(rt);
    }
}

#[test]
fn raw_service_register_call_unregister() {
    unsafe {
        let rt = rutis_runtime_new();
        let svc = b"math";
        let method = b"echo";
        let args = b"\x01\x02\x03\x04";
        let mut out = RutisBuf::EMPTY;

        assert_eq!(
            rutis_service_call_raw(
                rt,
                svc.as_ptr(),
                svc.len(),
                method.as_ptr(),
                method.len(),
                args.as_ptr(),
                args.len(),
                &mut out
            ),
            RUTIS_ERR_INVALID
        );
        assert_eq!(
            rutis_service_register_raw(
                rt,
                svc.as_ptr(),
                svc.len(),
                Some(add_service),
                ptr::null_mut()
            ),
            RUTIS_OK
        );
        assert_eq!(
            rutis_service_call_raw(
                rt,
                svc.as_ptr(),
                svc.len(),
                method.as_ptr(),
                method.len(),
                args.as_ptr(),
                args.len(),
                &mut out
            ),
            RUTIS_OK
        );
        assert_eq!(slice::from_raw_parts(out.ptr, out.len), args);
        rutis_buf_free(out);
        assert_eq!(
            rutis_service_unregister(rt, svc.as_ptr(), svc.len()),
            RUTIS_OK
        );
        rutis_runtime_free(rt);
    }
}

#[cfg(unix)]
#[test]
fn shm_c_abi_roundtrip_and_large_payload() {
    use rutis_ffi::{
        rutis_shm_close, rutis_shm_free, rutis_shm_pair, rutis_shm_recv, rutis_shm_send,
        RutisShmChannel,
    };
    unsafe {
        let mut a: *mut RutisShmChannel = ptr::null_mut();
        let mut b: *mut RutisShmChannel = ptr::null_mut();
        assert_eq!(rutis_shm_pair(&mut a, &mut b), RUTIS_OK);

        let payload = vec![0x5Au8; 1 << 20];
        let a_addr = a as usize;
        let payload_copy = payload.clone();
        let sender = std::thread::spawn(move || {
            let a_ptr = a_addr as *mut RutisShmChannel;
            assert_eq!(
                rutis_shm_send(a_ptr, payload_copy.as_ptr(), payload_copy.len()),
                RUTIS_OK
            );
            rutis_shm_close(a_ptr);
        });

        let mut msg = RutisBuf::EMPTY;
        assert_eq!(rutis_shm_recv(b, &mut msg), RUTIS_OK);
        assert_eq!(slice::from_raw_parts(msg.ptr, msg.len), payload.as_slice());
        rutis_buf_free(msg);

        let mut eof = RutisBuf::EMPTY;
        assert_eq!(rutis_shm_recv(b, &mut eof), RUTIS_NO_RESULT);
        sender.join().unwrap();

        rutis_shm_free(a);
        rutis_shm_free(b);
    }
}
