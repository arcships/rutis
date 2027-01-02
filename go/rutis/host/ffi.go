//go:build cgo && (darwin || linux || (windows && rutis_cpp))

package host

/*
#cgo !rutis_cpp CFLAGS: -I${SRCDIR}/../../../crates/rutis-ffi/include
#cgo rutis_cpp LDFLAGS: -lrutis_ffi
#cgo darwin,!rutis_cpp LDFLAGS: -L${SRCDIR}/../../../target/release -lrutis_ffi -Wl,-rpath,${SRCDIR}/../../../target/release
#cgo linux,!rutis_cpp LDFLAGS: -L${SRCDIR}/../../../target/release -lrutis_ffi -Wl,-rpath,${SRCDIR}/../../../target/release
#include <stdlib.h>
#include <stdint.h>
#include "rutis_ffi.h"

extern uint64_t rutis_cgo_fast_on_sync(uint64_t host, const char *event, uintptr_t handle, RutisError **out_err);
extern int32_t rutis_cgo_fast_service_register(uint64_t host, const char *service, uintptr_t handle, RutisError **out_err);
extern int32_t rutis_cgo_fast_service_register_methods(uint64_t host, const char *service, const char *methods_json, uintptr_t handle, RutisError **out_err);
*/
import "C"

import (
	"context"
	"encoding/json"
	"fmt"
	"math"
	"runtime"
	"strconv"
	"strings"
	"sync"
	"time"
	"unsafe"
)

// ABIVersion returns the C ABI version exported by librutis_ffi.
func ABIVersion() uint32 {
	return uint32(C.rutis_abi_version())
}

// ManifestJSON returns the canonical JSON manifest describing all 22 operations and schemas.
func ManifestJSON() string {
	return takeCString(C.rutis_manifest_json())
}

// Ping invokes system.ping and returns ABI version, ops version, and manifest SHA-256 digest.
func Ping(ctx context.Context) (*PingResult, error) {
	var out PingResult
	if err := callJSON(ctx, 0, "system.ping", nil, &out); err != nil {
		return nil, err
	}
	return &out, nil
}

// RawCall invokes a unary control-plane operation with raw JSON parameters.
// When ctx is cancellable, an Abort handle is attached and triggered via rutis_abort on cancellation.
func RawCall(ctx context.Context, handle uint64, op string, paramsJSON string) (string, error) {
	if ctx != nil && ctx.Done() != nil {
		if err := ctx.Err(); err != nil {
			return "", err
		}
		abort, err := newAbortHandle()
		if err != nil {
			return "", err
		}
		paramsJSON = injectAbortJSON(paramsJSON, abort.id)
		stop := context.AfterFunc(ctx, abort.Cancel)
		defer func() {
			stop()
			abort.Close()
		}()
	}
	return rawCallDirect(handle, op, paramsJSON)
}

func rawCallDirect(handle uint64, op string, paramsJSON string) (string, error) {
	cOp := C.CString(op)
	defer C.free(unsafe.Pointer(cOp))

	var cParams *C.char
	if paramsJSON != "" {
		cParams = C.CString(paramsJSON)
		defer C.free(unsafe.Pointer(cParams))
	}

	var cErr *C.RutisError
	raw := C.rutis_call(C.uint64_t(handle), cOp, cParams, &cErr)
	if cErr != nil {
		if raw != nil {
			C.rutis_free_string(raw)
		}
		return "", takeRutisError(cErr)
	}
	if raw == nil {
		return "", nil
	}
	return takeCString(raw), nil
}

func callJSON(ctx context.Context, handle uint64, op string, req any, resp any) error {
	paramsJSON := "{}"
	if req != nil {
		data, err := json.Marshal(req)
		if err != nil {
			return err
		}
		paramsJSON = string(data)
	}
	raw, err := RawCall(ctx, handle, op, paramsJSON)
	if err != nil {
		return err
	}
	if resp != nil && raw != "" {
		if err := json.Unmarshal([]byte(raw), resp); err != nil {
			return fmt.Errorf("decode %s response: %w", op, err)
		}
	}
	return nil
}

func injectAbortJSON(paramsJSON string, abortID uint64) string {
	trimmed := strings.TrimSpace(paramsJSON)
	if trimmed == "" || trimmed == "{}" {
		return fmt.Sprintf(`{"__abort":"%d"}`, abortID)
	}
	var fields map[string]json.RawMessage
	if err := json.Unmarshal([]byte(trimmed), &fields); err != nil {
		return paramsJSON
	}
	if fields == nil {
		fields = map[string]json.RawMessage{}
	}
	fields["__abort"] = json.RawMessage(`"` + strconv.FormatUint(abortID, 10) + `"`)
	encoded, err := json.Marshal(fields)
	if err != nil {
		return paramsJSON
	}
	return string(encoded)
}

type abortHandle struct {
	mu     sync.Mutex
	id     uint64
	closed bool
}

func newAbortHandle() (*abortHandle, error) {
	raw, err := rawCallDirect(0, "abort.create", "{}")
	if err != nil {
		return nil, err
	}
	var resp struct {
		Abort HandleID `json:"abort"`
	}
	if err := json.Unmarshal([]byte(raw), &resp); err != nil {
		return nil, fmt.Errorf("decode abort.create response: %w", err)
	}
	a := &abortHandle{id: uint64(resp.Abort)}
	runtime.SetFinalizer(a, (*abortHandle).finalize)
	return a, nil
}

func (a *abortHandle) Cancel() {
	a.mu.Lock()
	defer a.mu.Unlock()
	if !a.closed && a.id != 0 {
		C.rutis_abort(C.uint64_t(a.id))
	}
}

func (a *abortHandle) Close() {
	a.mu.Lock()
	if a.closed {
		a.mu.Unlock()
		return
	}
	a.closed = true
	id := a.id
	a.id = 0
	if id != 0 {
		C.rutis_drop(C.uint64_t(id))
	}
	a.mu.Unlock()
	runtime.SetFinalizer(a, nil)
}

func (a *abortHandle) finalize() {
	a.Close()
}

func dropHandle(id uint64) {
	if id != 0 {
		C.rutis_drop(C.uint64_t(id))
	}
}

func streamOpen(handle uint64, op string, paramsJSON string) (*C.RutisStream, error) {
	cOp := C.CString(op)
	defer C.free(unsafe.Pointer(cOp))

	var cParams *C.char
	if paramsJSON != "" {
		cParams = C.CString(paramsJSON)
		defer C.free(unsafe.Pointer(cParams))
	}

	var cErr *C.RutisError
	st := C.rutis_stream_open(C.uint64_t(handle), cOp, cParams, &cErr)
	if cErr != nil {
		if st != nil {
			C.rutis_stream_free(st)
		}
		return nil, takeRutisError(cErr)
	}
	return st, nil
}

func streamNext(stream *C.RutisStream, timeout time.Duration) (string, bool, error) {
	var cErr *C.RutisError
	raw := C.rutis_stream_next(stream, encodeTimeout(timeout), &cErr)
	if cErr != nil {
		if raw != nil {
			C.rutis_free_string(raw)
		}
		return "", false, takeRutisError(cErr)
	}
	if raw == nil {
		return "", false, nil
	}
	return takeCString(raw), true, nil
}

func streamFree(stream *C.RutisStream) {
	if stream != nil {
		C.rutis_stream_free(stream)
	}
}

func takeCString(ptr *C.char) string {
	if ptr == nil {
		return ""
	}
	defer C.rutis_free_string(ptr)
	return C.GoString(ptr)
}

func takeRutisBytes(buf C.RutisBytes) []byte {
	defer C.rutis_bytes_free(buf)
	if buf.len == 0 || buf.ptr == nil {
		return nil
	}
	out := make([]byte, int(buf.len))
	copy(out, unsafe.Slice((*byte)(unsafe.Pointer(buf.ptr)), int(buf.len)))
	return out
}

func takeRutisError(cErr *C.RutisError) error {
	if cErr == nil {
		return nil
	}
	defer C.rutis_error_free(cErr)

	code := uint32(C.rutis_error_code(cErr))
	msg := C.GoString(C.rutis_error_message(cErr))
	rawJSON := C.GoString(C.rutis_error_json(cErr))

	rerr := &RutisError{
		Code:    code,
		Message: msg,
		RawJSON: rawJSON,
	}
	if rawJSON != "" {
		_ = json.Unmarshal([]byte(rawJSON), rerr)
		if rerr.Code == 0 {
			rerr.Code = code
		}
		if rerr.Message == "" {
			rerr.Message = msg
		}
		rerr.RawJSON = rawJSON
	}
	return rerr
}

func encodeTimeout(d time.Duration) C.uint64_t {
	if d < 0 {
		return C.uint64_t(math.MaxUint64)
	}
	if d == 0 {
		return 0
	}
	ms := d.Milliseconds()
	if ms == 0 {
		ms = 1
	}
	return C.uint64_t(ms)
}

func bytesPtr(b []byte) (*C.uint8_t, C.size_t) {
	if len(b) == 0 {
		return nil, 0
	}
	return (*C.uint8_t)(unsafe.Pointer(&b[0])), C.size_t(len(b))
}
