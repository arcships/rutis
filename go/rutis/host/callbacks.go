//go:build cgo && (darwin || linux || (windows && rutis_cpp))

package host

/*
#include <stddef.h>
#include <stdint.h>
#include "rutis_ffi.h"
*/
import "C"

import (
	"runtime/cgo"
	"sync"
	"unsafe"
)

type eventSlot struct {
	mu sync.RWMutex
	fn EventHandler
}

func (s *eventSlot) load() EventHandler {
	s.mu.RLock()
	fn := s.fn
	s.mu.RUnlock()
	return fn
}

func (s *eventSlot) clear() {
	s.mu.Lock()
	s.fn = nil
	s.mu.Unlock()
}

type serviceSlot struct {
	mu sync.RWMutex
	fn ServiceHandler
}

func (s *serviceSlot) load() ServiceHandler {
	s.mu.RLock()
	fn := s.fn
	s.mu.RUnlock()
	return fn
}

func (s *serviceSlot) clear() {
	s.mu.Lock()
	s.fn = nil
	s.mu.Unlock()
}

func copyCBytes(ptr *C.uint8_t, n C.size_t) []byte {
	if n == 0 || ptr == nil {
		return nil
	}
	out := make([]byte, int(n))
	copy(out, unsafe.Slice((*byte)(unsafe.Pointer(ptr)), int(n)))
	return out
}

func writeRutisBytes(outResult *C.RutisBytes, data []byte) {
	if outResult == nil || len(data) == 0 {
		return
	}
	buf := C.rutis_bytes_alloc(C.size_t(len(data)))
	if buf.ptr != nil {
		copy(unsafe.Slice((*byte)(unsafe.Pointer(buf.ptr)), len(data)), data)
	}
	*outResult = buf
}

//export rutisGoEventCallback
func rutisGoEventCallback(
	payload *C.uint8_t,
	payloadLen C.size_t,
	userdata C.uintptr_t,
	outResult *C.RutisBytes,
) (rc C.int32_t) {
	defer func() {
		if recover() != nil {
			rc = -1
		}
	}()

	slot, ok := cgo.Handle(userdata).Value().(*eventSlot)
	if !ok || slot == nil {
		return -1
	}
	fn := slot.load()
	if fn == nil {
		return C.RUTIS_FAST_NO_RESULT
	}

	res, handled, err := fn(copyCBytes(payload, payloadLen))
	if err != nil {
		return -1
	}
	if !handled {
		return C.RUTIS_FAST_NO_RESULT
	}
	writeRutisBytes(outResult, res)
	return C.RUTIS_FAST_OK
}

//export rutisGoServiceCallback
func rutisGoServiceCallback(
	method *C.char,
	methodLen C.size_t,
	payload *C.uint8_t,
	payloadLen C.size_t,
	userdata C.uintptr_t,
	outResult *C.RutisBytes,
) (rc C.int32_t) {
	defer func() {
		if recover() != nil {
			rc = -1
		}
	}()

	slot, ok := cgo.Handle(userdata).Value().(*serviceSlot)
	if !ok || slot == nil {
		return -1
	}
	fn := slot.load()
	if fn == nil {
		return -1
	}

	var methodStr string
	if methodLen > 0 && method != nil {
		methodStr = string(unsafe.Slice((*byte)(unsafe.Pointer(method)), int(methodLen)))
	}

	res, err := fn(methodStr, copyCBytes(payload, payloadLen))
	if err != nil {
		return -1
	}
	writeRutisBytes(outResult, res)
	return C.RUTIS_FAST_OK
}
