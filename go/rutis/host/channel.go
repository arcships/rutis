//go:build cgo && (darwin || linux || (windows && rutis_cpp))

package host

/*
#include <stdlib.h>
#include <stdint.h>
#include "rutis_ffi.h"
*/
import "C"

import (
	"context"
	"io"
	"runtime"
	"sync"
	"sync/atomic"
	"time"
)

// Channel wraps an owned native rutis channel endpoint (memory or POSIX SHM).
// Send and Recv methods are safe to call concurrently from separate goroutines.
type Channel struct {
	id        atomic.Uint64
	closeOnce sync.Once
}

func newChannel(id uint64) *Channel {
	ch := &Channel{}
	ch.id.Store(id)
	runtime.SetFinalizer(ch, (*Channel).finalize)
	return ch
}

// MemoryPair creates an in-process full-duplex memory channel pair.
func MemoryPair() (*Channel, *Channel, error) {
	var resp struct {
		Left  HandleID `json:"left"`
		Right HandleID `json:"right"`
	}
	if err := callJSON(context.Background(), 0, "channel.memoryPair", nil, &resp); err != nil {
		return nil, nil, err
	}
	return newChannel(uint64(resp.Left)), newChannel(uint64(resp.Right)), nil
}

// SHMPair creates a paired POSIX shared-memory SPSC ring channel.
// Pass ringCapacity <= 0 to use the runtime default capacity.
func SHMPair(ringCapacity int) (*Channel, *Channel, error) {
	var req any
	if ringCapacity > 0 {
		req = struct {
			RingCapacity int `json:"ringCapacity"`
		}{RingCapacity: ringCapacity}
	}
	var resp struct {
		Left  HandleID `json:"left"`
		Right HandleID `json:"right"`
	}
	if err := callJSON(context.Background(), 0, "channel.shmPair", req, &resp); err != nil {
		return nil, nil, err
	}
	return newChannel(uint64(resp.Left)), newChannel(uint64(resp.Right)), nil
}

// SHMCreate creates the host endpoint and peer file descriptors for a cross-process SHM channel.
func SHMCreate(ringCapacity int) (*SHMCreateResult, error) {
	var req any
	if ringCapacity > 0 {
		req = struct {
			RingCapacity int `json:"ringCapacity"`
		}{RingCapacity: ringCapacity}
	}
	var resp struct {
		HostChannel    HandleID `json:"hostChannel"`
		SHMFD          int32    `json:"shmFd"`
		PeerSendWakeFD int32    `json:"peerSendWakeFd"`
		PeerRecvWakeFD int32    `json:"peerRecvWakeFd"`
	}
	if err := callJSON(context.Background(), 0, "channel.shmCreate", req, &resp); err != nil {
		return nil, err
	}
	return &SHMCreateResult{
		HostChannel:    newChannel(uint64(resp.HostChannel)),
		SHMFD:          resp.SHMFD,
		PeerSendWakeFD: resp.PeerSendWakeFD,
		PeerRecvWakeFD: resp.PeerRecvWakeFD,
	}, nil
}

// SHMAttach attaches a peer endpoint from shared-memory and wakeup socket descriptors.
func SHMAttach(shmFD, sendWakeFD, recvWakeFD int32) (*Channel, error) {
	req := struct {
		SHMFD      int32 `json:"shmFd"`
		SendWakeFD int32 `json:"sendWakeFd"`
		RecvWakeFD int32 `json:"recvWakeFd"`
	}{
		SHMFD:      shmFD,
		SendWakeFD: sendWakeFD,
		RecvWakeFD: recvWakeFD,
	}
	var resp struct {
		Channel HandleID `json:"channel"`
	}
	if err := callJSON(context.Background(), 0, "channel.shmAttach", req, &resp); err != nil {
		return nil, err
	}
	return newChannel(uint64(resp.Channel)), nil
}

// Handle returns the underlying numeric FFI handle ID (0 after Close).
func (c *Channel) Handle() uint64 {
	return c.id.Load()
}

// Send transmits one binary frame.
func (c *Channel) Send(frame []byte) error {
	id := c.id.Load()
	if id == 0 {
		return ErrChannelClosed
	}
	ptr, n := bytesPtr(frame)
	var cErr *C.RutisError
	rc := C.rutis_channel_send(C.uint64_t(id), ptr, n, &cErr)
	runtime.KeepAlive(c)
	if rc != 0 || cErr != nil {
		return takeRutisError(cErr)
	}
	return nil
}

// SendBatch packs frames with PackBatch and sends them in one FFI crossing.
func (c *Channel) SendBatch(frames [][]byte) (int, error) {
	if len(frames) == 0 {
		if c.id.Load() == 0 {
			return 0, ErrChannelClosed
		}
		return 0, nil
	}
	return c.SendPackedBatch(PackBatch(frames))
}

// SendPackedBatch sends an already packed [u32_le len][bytes]... batch in one FFI crossing.
func (c *Channel) SendPackedBatch(packed []byte) (int, error) {
	id := c.id.Load()
	if id == 0 {
		return 0, ErrChannelClosed
	}
	ptr, n := bytesPtr(packed)
	var sentCount C.size_t
	var cErr *C.RutisError
	rc := C.rutis_channel_send_batch(C.uint64_t(id), ptr, n, &sentCount, &cErr)
	runtime.KeepAlive(c)
	if rc != 0 || cErr != nil {
		return 0, takeRutisError(cErr)
	}
	return int(sentCount), nil
}

// Recv receives one binary frame, returning io.EOF on clean peer close.
// Pass NoTimeout (-1) to block indefinitely.
func (c *Channel) Recv(timeout time.Duration) ([]byte, error) {
	id := c.id.Load()
	if id == 0 {
		return nil, ErrChannelClosed
	}
	var outFrame C.RutisBytes
	var cErr *C.RutisError
	rc := C.rutis_channel_recv(C.uint64_t(id), encodeTimeout(timeout), &outFrame, &cErr)
	runtime.KeepAlive(c)
	switch rc {
	case 0:
		data := takeRutisBytes(outFrame)
		if data == nil {
			return []byte{}, nil
		}
		return data, nil
	case 1:
		C.rutis_bytes_free(outFrame)
		return nil, io.EOF
	default:
		C.rutis_bytes_free(outFrame)
		return nil, takeRutisError(cErr)
	}
}

// RecvInto receives the next frame directly into dst without allocating a C buffer.
// On ErrBufferTooSmall, the frame remains unread in the channel and the returned int
// is the exact byte length required to receive it on retry.
// Returns io.EOF on clean peer close.
func (c *Channel) RecvInto(dst []byte, timeout time.Duration) (int, error) {
	id := c.id.Load()
	if id == 0 {
		return 0, ErrChannelClosed
	}
	ptr, capLen := bytesPtr(dst)
	var outLen C.size_t
	var cErr *C.RutisError
	rc := C.rutis_channel_recv_into(C.uint64_t(id), encodeTimeout(timeout), ptr, capLen, &outLen, &cErr)
	runtime.KeepAlive(c)
	switch rc {
	case 0:
		return int(outLen), nil
	case 1:
		return 0, io.EOF
	default:
		return int(outLen), takeRutisError(cErr)
	}
}

// RecvBatch waits up to timeout for at least one frame, then drains queued frames
// up to maxFrames and maxBytes in one FFI crossing.
func (c *Channel) RecvBatch(timeout time.Duration, maxFrames, maxBytes int) ([][]byte, error) {
	id := c.id.Load()
	if id == 0 {
		return nil, ErrChannelClosed
	}
	if maxFrames <= 0 {
		maxFrames = DefaultMaxBatchFrames
	}
	if maxBytes <= 0 {
		maxBytes = DefaultMaxBatchBytes
	}
	var outPacked C.RutisBytes
	var cErr *C.RutisError
	rc := C.rutis_channel_recv_batch(
		C.uint64_t(id),
		encodeTimeout(timeout),
		C.size_t(maxFrames),
		C.size_t(maxBytes),
		&outPacked,
		&cErr,
	)
	runtime.KeepAlive(c)
	switch rc {
	case 0:
		raw := takeRutisBytes(outPacked)
		return UnpackBatch(raw)
	case 1:
		C.rutis_bytes_free(outPacked)
		return nil, io.EOF
	default:
		C.rutis_bytes_free(outPacked)
		return nil, takeRutisError(cErr)
	}
}

// TryRecvBatch drains currently queued frames without blocking.
// Returns (nil, nil) when open with zero queued frames, or (nil, io.EOF) on clean close.
func (c *Channel) TryRecvBatch(maxFrames, maxBytes int) ([][]byte, error) {
	id := c.id.Load()
	if id == 0 {
		return nil, ErrChannelClosed
	}
	if maxFrames <= 0 {
		maxFrames = DefaultMaxBatchFrames
	}
	if maxBytes <= 0 {
		maxBytes = DefaultMaxBatchBytes
	}
	var outPacked C.RutisBytes
	var cErr *C.RutisError
	rc := C.rutis_channel_try_recv_batch(
		C.uint64_t(id),
		C.size_t(maxFrames),
		C.size_t(maxBytes),
		&outPacked,
		&cErr,
	)
	runtime.KeepAlive(c)
	switch rc {
	case 0:
		raw := takeRutisBytes(outPacked)
		if len(raw) == 0 {
			return nil, nil
		}
		return UnpackBatch(raw)
	case 1:
		C.rutis_bytes_free(outPacked)
		return nil, io.EOF
	default:
		C.rutis_bytes_free(outPacked)
		return nil, takeRutisError(cErr)
	}
}

// Close closes the channel endpoint with kind "done" and releases the handle idempotently.
func (c *Channel) Close() error {
	return c.CloseWith("done", "")
}

// CloseWith closes the channel endpoint with an explicit close kind ("done", "replaced",
// or "rejected") and optional reason, then releases the underlying FFI handle idempotently.
func (c *Channel) CloseWith(kind, reason string) error {
	var closeErr error
	c.closeOnce.Do(func() {
		id := c.id.Swap(0)
		runtime.SetFinalizer(c, nil)
		if id == 0 {
			return
		}
		req := struct {
			Kind   string `json:"kind,omitempty"`
			Reason string `json:"reason,omitempty"`
		}{
			Kind:   kind,
			Reason: reason,
		}
		if err := callJSON(context.Background(), id, "channel.close", req, nil); err != nil {
			closeErr = err
		}
		dropHandle(id)
	})
	return closeErr
}

func (c *Channel) finalize() {
	if id := c.id.Swap(0); id != 0 {
		dropHandle(id)
	}
}

// SHMCreateResult holds the host channel and peer file descriptors created by SHMCreate.
type SHMCreateResult struct {
	HostChannel    *Channel
	SHMFD          int32
	PeerSendWakeFD int32
	PeerRecvWakeFD int32
}

// PeerChannel adapts Channel to the Send/Recv/Close(reason) interface used by internal/peer.
type PeerChannel struct {
	ch *Channel
}

// AsPeerChannel returns a PeerChannel adapter backed by this Channel.
func (c *Channel) AsPeerChannel() *PeerChannel {
	return &PeerChannel{ch: c}
}

func (p *PeerChannel) Send(message []byte) error {
	return p.ch.Send(message)
}

func (p *PeerChannel) Recv() ([]byte, error) {
	return p.ch.Recv(NoTimeout)
}

func (p *PeerChannel) Close(reason string) {
	if reason == "" {
		_ = p.ch.CloseWith("done", "")
		return
	}
	_ = p.ch.CloseWith("done", reason)
}
