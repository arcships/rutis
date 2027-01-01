//go:build cgo && (darwin || linux || (windows && rutis_cpp))

package host

/*
#include <stdlib.h>
#include <stdint.h>
#include "rutis_ffi.h"

extern uint64_t rutis_cgo_fast_on_sync(uint64_t host, const char *event, uintptr_t handle, RutisError **out_err);
extern int32_t rutis_cgo_fast_service_register(uint64_t host, const char *service, uintptr_t handle, RutisError **out_err);
extern int32_t rutis_cgo_fast_service_register_methods(uint64_t host, const char *service, const char *methods_json, uintptr_t handle, RutisError **out_err);
*/
import "C"

import (
	"encoding/json"
	"runtime"
	"runtime/cgo"
	"unsafe"
)

// OnSync registers a synchronous binary event listener directly on the Host EventBus.
func (h *Host) OnSync(event string, fn EventHandler) (uint64, error) {
	if fn == nil {
		return 0, &RutisError{Code: ErrCodeInvalidParams, Kind: "invalid_params", Message: "nil event handler"}
	}
	id, err := h.activeID()
	if err != nil {
		return 0, err
	}
	slot := &eventSlot{fn: fn}
	handle := cgo.NewHandle(slot)

	cEvent := C.CString(event)
	defer C.free(unsafe.Pointer(cEvent))

	var cErr *C.RutisError
	listenerID := uint64(C.rutis_cgo_fast_on_sync(C.uint64_t(id), cEvent, C.uintptr_t(handle), &cErr))
	runtime.KeepAlive(h)
	if listenerID == 0 || cErr != nil {
		handle.Delete()
		return 0, takeRutisError(cErr)
	}

	h.cbMu.Lock()
	h.eventHandles[listenerID] = eventRegistration{slot: slot, handle: handle}
	h.cbMu.Unlock()
	return listenerID, nil
}

// Off unregisters a fast event listener returned by OnSync (safe to call reentrantly).
func (h *Host) Off(listenerID uint64) error {
	id, err := h.activeID()
	if err != nil {
		return err
	}
	var cErr *C.RutisError
	rc := C.rutis_fast_off(C.uint64_t(id), C.uint64_t(listenerID), &cErr)
	runtime.KeepAlive(h)
	if rc != 0 || cErr != nil {
		return takeRutisError(cErr)
	}

	h.cbMu.Lock()
	if reg, ok := h.eventHandles[listenerID]; ok {
		reg.slot.clear()
		delete(h.eventHandles, listenerID)
		h.retiredHandles = append(h.retiredHandles, reg.handle)
	}
	h.cbMu.Unlock()
	return nil
}

// BailInto dispatches a synchronous bail event on the Host EventBus into dst.
// Returns (n, true, nil) when a listener produced a result, (0, false, nil) when none did,
// or (needed, false, ErrBufferTooSmall) when dst is too small.
func (h *Host) BailInto(event string, payload []byte, dst []byte) (int, bool, error) {
	id, err := h.activeID()
	if err != nil {
		return 0, false, err
	}
	cEvent := C.CString(event)
	defer C.free(unsafe.Pointer(cEvent))

	inPtr, inLen := bytesPtr(payload)
	outPtr, outCap := bytesPtr(dst)
	var outLen C.size_t
	var cErr *C.RutisError
	rc := C.rutis_fast_bail_into(
		C.uint64_t(id),
		cEvent,
		inPtr,
		inLen,
		outPtr,
		outCap,
		&outLen,
		&cErr,
	)
	runtime.KeepAlive(h)
	switch rc {
	case 0:
		return int(outLen), true, nil
	case 1:
		return 0, false, nil
	default:
		return int(outLen), false, takeRutisError(cErr)
	}
}

// Emit enqueues a raw binary event on the Host EventBus (reentrant-safe).
func (h *Host) Emit(event string, payload []byte) error {
	id, err := h.activeID()
	if err != nil {
		return err
	}
	cEvent := C.CString(event)
	defer C.free(unsafe.Pointer(cEvent))

	inPtr, inLen := bytesPtr(payload)
	var cErr *C.RutisError
	rc := C.rutis_fast_emit(C.uint64_t(id), cEvent, inPtr, inLen, &cErr)
	runtime.KeepAlive(h)
	if rc != 0 || cErr != nil {
		return takeRutisError(cErr)
	}
	return nil
}

// RegisterService registers a native Go service into the Host kernel under host_key(name).
// The service is callable via both CallServiceInto and Call, and is visible in Status.
func (h *Host) RegisterService(name string, fn ServiceHandler) error {
	return h.RegisterServiceWithMethods(name, nil, fn)
}

// RegisterServiceWithMethods registers a native Go service with explicit exported method
// names so cross-language runtime plugins (Bun, Python, Node, Go, Swift) and remote peers
// can inject and call it.
func (h *Host) RegisterServiceWithMethods(name string, methods []string, fn ServiceHandler) error {
	if fn == nil {
		return &RutisError{Code: ErrCodeInvalidParams, Kind: "invalid_params", Message: "nil service handler"}
	}
	id, err := h.activeID()
	if err != nil {
		return err
	}
	var cMethods *C.char
	if len(methods) > 0 {
		raw, err := json.Marshal(methods)
		if err != nil {
			return err
		}
		cMethods = C.CString(string(raw))
		defer C.free(unsafe.Pointer(cMethods))
	}
	slot := &serviceSlot{fn: fn}
	handle := cgo.NewHandle(slot)

	cName := C.CString(name)
	defer C.free(unsafe.Pointer(cName))

	var cErr *C.RutisError
	var rc C.int32_t
	if cMethods != nil {
		rc = C.rutis_cgo_fast_service_register_methods(C.uint64_t(id), cName, cMethods, C.uintptr_t(handle), &cErr)
	} else {
		rc = C.rutis_cgo_fast_service_register(C.uint64_t(id), cName, C.uintptr_t(handle), &cErr)
	}
	runtime.KeepAlive(h)
	if rc != 0 || cErr != nil {
		handle.Delete()
		return takeRutisError(cErr)
	}

	h.cbMu.Lock()
	if prev, ok := h.serviceHandles[name]; ok {
		prev.slot.clear()
		prev.handle.Delete()
	}
	h.serviceHandles[name] = serviceRegistration{slot: slot, handle: handle}
	h.cbMu.Unlock()
	return nil
}

// UnregisterService withdraws a fast native service from the Host kernel.
func (h *Host) UnregisterService(name string) error {
	id, err := h.activeID()
	if err != nil {
		return err
	}
	cName := C.CString(name)
	defer C.free(unsafe.Pointer(cName))

	var cErr *C.RutisError
	rc := C.rutis_fast_service_unregister(C.uint64_t(id), cName, &cErr)
	runtime.KeepAlive(h)
	if rc != 0 || cErr != nil {
		return takeRutisError(cErr)
	}

	h.cbMu.Lock()
	if prev, ok := h.serviceHandles[name]; ok {
		prev.slot.clear()
		prev.handle.Delete()
		delete(h.serviceHandles, name)
	}
	h.cbMu.Unlock()
	return nil
}

// CallServiceInto invokes service.method on the Host and writes the raw response into dst.
// On ErrBufferTooSmall, the returned int is the exact byte length required.
func (h *Host) CallServiceInto(service, method string, payload []byte, dst []byte) (int, error) {
	id, err := h.activeID()
	if err != nil {
		return 0, err
	}
	cSvc := C.CString(service)
	defer C.free(unsafe.Pointer(cSvc))
	cMethod := C.CString(method)
	defer C.free(unsafe.Pointer(cMethod))

	inPtr, inLen := bytesPtr(payload)
	outPtr, outCap := bytesPtr(dst)
	var outLen C.size_t
	var cErr *C.RutisError
	rc := C.rutis_fast_service_call_into(
		C.uint64_t(id),
		cSvc,
		cMethod,
		inPtr,
		inLen,
		outPtr,
		outCap,
		&outLen,
		&cErr,
	)
	runtime.KeepAlive(h)
	if rc != 0 || cErr != nil {
		return int(outLen), takeRutisError(cErr)
	}
	return int(outLen), nil
}

func (h *Host) releaseCallbacks() {
	h.cbMu.Lock()
	defer h.cbMu.Unlock()
	for id, reg := range h.eventHandles {
		reg.slot.clear()
		reg.handle.Delete()
		delete(h.eventHandles, id)
	}
	for _, handle := range h.retiredHandles {
		handle.Delete()
	}
	h.retiredHandles = nil
	for name, reg := range h.serviceHandles {
		reg.slot.clear()
		reg.handle.Delete()
		delete(h.serviceHandles, name)
	}
}
