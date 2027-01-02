//go:build cgo && (darwin || linux || (windows && rutis_cpp))

package host_test

import (
	"bytes"
	"context"
	"errors"
	"testing"
	"time"

	"github.com/arcships/rutis/go/rutis/host"
)

func TestSHMCreateAttachAndRejectedClose(t *testing.T) {
	created, err := host.SHMCreate(65536)
	if err != nil {
		t.Fatalf("SHMCreate() error: %v", err)
	}
	defer created.HostChannel.Close()

	peerCh, err := host.SHMAttach(created.SHMFD, created.PeerSendWakeFD, created.PeerRecvWakeFD)
	if err != nil {
		t.Fatalf("SHMAttach() error: %v", err)
	}
	defer peerCh.Close()

	if err := created.HostChannel.Send([]byte("cross-proc-shm")); err != nil {
		t.Fatalf("HostChannel.Send() error: %v", err)
	}
	got, err := peerCh.Recv(200 * time.Millisecond)
	if err != nil || !bytes.Equal(got, []byte("cross-proc-shm")) {
		t.Fatalf("peerCh.Recv() = %q, %v; want cross-proc-shm", got, err)
	}

	if err := created.HostChannel.CloseWith("rejected", "bad-token"); err != nil {
		t.Fatalf("HostChannel.CloseWith(rejected) error: %v", err)
	}
	if _, err := peerCh.Recv(200 * time.Millisecond); !errors.Is(err, host.ErrChannelRejected) {
		t.Fatalf("peerCh.Recv(after rejected) err = %v, want ErrChannelRejected", err)
	}
}

func TestFastServiceHotReplaceBailBufferAndPanicRecovery(t *testing.T) {
	ctx := context.Background()
	h, err := host.Start(ctx, host.StartOptions{
		Config: map[string]any{"id": "go-edge-host"},
	})
	if err != nil {
		t.Fatalf("Start() error: %v", err)
	}
	defer h.Close()

	// BailInto ErrBufferTooSmall returns exact needed length.
	bailID, err := h.OnSync("cfg/lookup", func(payload []byte) ([]byte, bool, error) {
		return append([]byte("val:"), payload...), true, nil
	})
	if err != nil {
		t.Fatalf("OnSync() error: %v", err)
	}
	defer h.Off(bailID)

	tiny := make([]byte, 2)
	needed, ok, err := h.BailInto("cfg/lookup", []byte("abc"), tiny)
	if !errors.Is(err, host.ErrBufferTooSmall) || ok || needed != 7 {
		t.Fatalf("BailInto(tiny) = %d, %v, %v; want 7, false, ErrBufferTooSmall", needed, ok, err)
	}
	full := make([]byte, needed)
	gotLen, ok, err := h.BailInto("cfg/lookup", []byte("abc"), full)
	if err != nil || !ok || !bytes.Equal(full[:gotLen], []byte("val:abc")) {
		t.Fatalf("BailInto(full) = %q, %v, %v; want val:abc", full[:gotLen], ok, err)
	}

	// Panic inside Go fast callback is caught and converted to ErrRemoteThrown rather than aborting process.
	panicID, err := h.OnSync("panic/test", func([]byte) ([]byte, bool, error) {
		panic("boom")
	})
	if err != nil {
		t.Fatalf("OnSync(panic/test) error: %v", err)
	}
	defer h.Off(panicID)
	if _, _, err := h.BailInto("panic/test", nil, full); !errors.Is(err, host.ErrRemoteThrown) {
		t.Fatalf("BailInto(panic/test) err = %v, want ErrRemoteThrown", err)
	}

	// RegisterService hot-replace replaces v1 with v2 cleanly without leaking cgo.Handle.
	if err := h.RegisterService("svc", func(method string, payload []byte) ([]byte, error) {
		return append([]byte("v1:"), payload...), nil
	}); err != nil {
		t.Fatalf("RegisterService(v1) error: %v", err)
	}
	if err := h.RegisterService("svc", func(method string, payload []byte) ([]byte, error) {
		return append([]byte("v2:"), payload...), nil
	}); err != nil {
		t.Fatalf("RegisterService(v2) error: %v", err)
	}
	buf := make([]byte, 32)
	n, err := h.CallServiceInto("svc", "get", []byte("k"), buf)
	if err != nil || !bytes.Equal(buf[:n], []byte("v2:k")) {
		t.Fatalf("CallServiceInto(v2) = %q, %v; want v2:k", buf[:n], err)
	}
}

func TestReloadAndCancelledContext(t *testing.T) {
	ctx := context.Background()
	h, err := host.Start(ctx, host.StartOptions{
		Config: map[string]any{"id": "go-reload-host"},
	})
	if err != nil {
		t.Fatalf("Start() error: %v", err)
	}
	defer h.Close()

	reloaded, err := h.Reload(ctx, map[string]any{"id": "go-reload-host", "rows": []any{}})
	if err != nil {
		t.Fatalf("Reload() error: %v", err)
	}
	if reloaded.Rows != 0 {
		t.Fatalf("Reload().Rows = %d, want 0", reloaded.Rows)
	}

	cancelledCtx, cancel := context.WithCancel(ctx)
	cancel()
	if _, err := host.Ping(cancelledCtx); !errors.Is(err, context.Canceled) {
		t.Fatalf("Ping(cancelledCtx) err = %v, want context.Canceled", err)
	}
	if _, err := h.Watch(cancelledCtx, host.WatchOptions{Loader: true}); !errors.Is(err, context.Canceled) {
		t.Fatalf("Watch(cancelledCtx) err = %v, want context.Canceled", err)
	}
}
