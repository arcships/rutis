//go:build cgo && (darwin || linux || (windows && rutis_cpp))

package host_test

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"io"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"github.com/arcships/rutis/go/rutis/host"
	"github.com/arcships/rutis/go/rutis/internal/peer"
	"github.com/arcships/rutis/go/rutis/internal/testleak"
)

func TestMain(m *testing.M) {
	testleak.Verify(m)
}

func TestABIManifestPingAndConcurrentErrors(t *testing.T) {
	if got := host.ABIVersion(); got != 1 {
		t.Fatalf("ABIVersion() = %d, want 1", got)
	}

	var manifest struct {
		ABIVersion uint32           `json:"abi_version"`
		Digest     string           `json:"digest"`
		Ops        []map[string]any `json:"ops"`
	}
	if err := json.Unmarshal([]byte(host.ManifestJSON()), &manifest); err != nil {
		t.Fatalf("ManifestJSON() invalid JSON: %v", err)
	}
	if manifest.ABIVersion != 1 || len(manifest.Digest) != 64 || len(manifest.Ops) != 22 {
		t.Fatalf("unexpected manifest header: abi=%d digestLen=%d ops=%d", manifest.ABIVersion, len(manifest.Digest), len(manifest.Ops))
	}

	pong, err := host.Ping(context.Background())
	if err != nil {
		t.Fatalf("Ping() error: %v", err)
	}
	if pong.ABIVersion != 1 || pong.ManifestDigest != manifest.Digest {
		t.Fatalf("Ping() = %+v, want abi=1 digest=%q", pong, manifest.Digest)
	}

	// Verify per-call RutisError isolation across 8 concurrent goroutines.
	var wg sync.WaitGroup
	errCh := make(chan error, 8*25)
	for g := range 8 {
		wg.Add(1)
		go func(idx int) {
			defer wg.Done()
			ctx := context.Background()
			for round := range 25 {
				var (
					callErr  error
					wantCode uint32
					wantErr  error
				)
				switch (idx + round) % 4 {
				case 0:
					_, callErr = host.RawCall(ctx, 1, "host.watch", `{}`)
					wantCode, wantErr = host.ErrCodeModeMismatch, host.ErrModeMismatch
				case 1:
					_, callErr = host.RawCall(ctx, 0, "unknown.op", `{}`)
					wantCode, wantErr = host.ErrCodeInvalidOp, host.ErrInvalidOp
				case 2:
					_, callErr = host.RawCall(ctx, 0, "system.ping", `{"bad":1}`)
					wantCode, wantErr = host.ErrCodeInvalidParams, host.ErrInvalidParams
				default:
					_, callErr = host.RawCall(ctx, 999999, "host.status", `{}`)
					wantCode, wantErr = host.ErrCodeInvalidHandle, host.ErrInvalidHandle
				}
				var rerr *host.RutisError
				if !errors.Is(callErr, wantErr) || !errors.As(callErr, &rerr) || rerr.Code != wantCode {
					errCh <- errors.New("unexpected RutisError code or sentinel mismatch")
					return
				}
				var env struct {
					Code uint32 `json:"code"`
				}
				if err := json.Unmarshal([]byte(rerr.RawJSON), &env); err != nil || env.Code != rerr.Code {
					errCh <- errors.New("error RawJSON code mismatch")
					return
				}
			}
		}(g)
	}
	wg.Wait()
	close(errCh)
	for err := range errCh {
		t.Fatalf("concurrent error safety failure: %v", err)
	}
}

func TestPackUnpackBatch(t *testing.T) {
	in := [][]byte{[]byte("f1"), {}, []byte("frame-two"), []byte("f3")}
	got, err := host.UnpackBatch(host.PackBatch(in))
	if err != nil || len(got) != len(in) {
		t.Fatalf("UnpackBatch() = %d, %v; want %d", len(got), err, len(in))
	}
	for i := range in {
		if !bytes.Equal(got[i], in[i]) {
			t.Fatalf("frame[%d] = %q, want %q", i, got[i], in[i])
		}
	}
	if _, err := host.UnpackBatch([]byte{1, 2}); !errors.Is(err, host.ErrInvalidParams) {
		t.Fatalf("truncated header err = %v, want ErrInvalidParams", err)
	}
	if _, err := host.UnpackBatch([]byte{5, 0, 0, 0, 'a', 'b'}); !errors.Is(err, host.ErrInvalidParams) {
		t.Fatalf("truncated payload err = %v, want ErrInvalidParams", err)
	}
}

func TestChannelMemoryAndSHM(t *testing.T) {
	cases := []struct {
		name string
		open func() (*host.Channel, *host.Channel, error)
	}{
		{name: "MemoryPair", open: host.MemoryPair},
		{name: "SHMPair", open: func() (*host.Channel, *host.Channel, error) { return host.SHMPair(65536) }},
	}

	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			left, right, err := tc.open()
			if err != nil {
				t.Fatalf("open pair failed: %v", err)
			}
			defer left.Close()
			defer right.Close()

			if empty, err := right.TryRecvBatch(64, 65536); err != nil || len(empty) != 0 {
				t.Fatalf("TryRecvBatch(empty) = %d, %v", len(empty), err)
			}
			if _, err := right.Recv(15 * time.Millisecond); !errors.Is(err, host.ErrRecvTimeout) {
				t.Fatalf("Recv(timeout) err = %v, want ErrRecvTimeout", err)
			}

			// Send + RecvInto with exact ErrBufferTooSmall retry and zero frame loss.
			payload := []byte("hello-binary-channel-frame")
			if err := left.Send(payload); err != nil {
				t.Fatalf("Send() error: %v", err)
			}
			needed, err := right.RecvInto(make([]byte, 4), 200*time.Millisecond)
			if !errors.Is(err, host.ErrBufferTooSmall) || needed != len(payload) {
				t.Fatalf("RecvInto(tiny) = %d, %v; want %d, ErrBufferTooSmall", needed, err, len(payload))
			}
			exact := make([]byte, needed)
			gotLen, err := right.RecvInto(exact, 200*time.Millisecond)
			if err != nil || gotLen != len(payload) || !bytes.Equal(exact[:gotLen], payload) {
				t.Fatalf("RecvInto(exact) = %q (%d), %v", exact[:gotLen], gotLen, err)
			}

			// Single Send + Recv roundtrip.
			if err := left.Send([]byte("single-frame")); err != nil {
				t.Fatalf("Send(single) error: %v", err)
			}
			if got, err := right.Recv(200 * time.Millisecond); err != nil || !bytes.Equal(got, []byte("single-frame")) {
				t.Fatalf("Recv(single) = %q, %v", got, err)
			}

			// SendBatch + RecvBatch roundtrip.
			batch := [][]byte{[]byte("f1"), []byte("frame-two"), []byte("f3")}
			if sent, err := left.SendBatch(batch); err != nil || sent != len(batch) {
				t.Fatalf("SendBatch() = %d, %v", sent, err)
			}
			recvBatch, err := right.RecvBatch(500*time.Millisecond, 64, 65536)
			if err != nil || len(recvBatch) != len(batch) {
				t.Fatalf("RecvBatch() = %d, %v", len(recvBatch), err)
			}
			for i := range batch {
				if !bytes.Equal(recvBatch[i], batch[i]) {
					t.Fatalf("RecvBatch()[%d] = %q, want %q", i, recvBatch[i], batch[i])
				}
			}

			// SendBatch + TryRecvBatch roundtrip.
			if sent, err := left.SendBatch([][]byte{[]byte("nb-1"), []byte("nb-2")}); err != nil || sent != 2 {
				t.Fatalf("SendBatch(2) = %d, %v", sent, err)
			}
			if got2, err := right.TryRecvBatch(64, 65536); err != nil || len(got2) != 2 || !bytes.Equal(got2[0], []byte("nb-1")) || !bytes.Equal(got2[1], []byte("nb-2")) {
				t.Fatalf("TryRecvBatch(2) = %q, %v", got2, err)
			}

			// PeerChannel adapter matches internal/peer.Channel interface.
			var peerCh peer.Channel = left.AsPeerChannel()
			if err := peerCh.Send([]byte("via-peer")); err != nil {
				t.Fatalf("peerCh.Send() error: %v", err)
			}
			if gotPeer, err := right.Recv(200 * time.Millisecond); err != nil || !bytes.Equal(gotPeer, []byte("via-peer")) {
				t.Fatalf("Recv(via-peer) = %q, %v", gotPeer, err)
			}

			// Clean close signals io.EOF on peer.
			if err := left.CloseWith("done", ""); err != nil {
				t.Fatalf("left.CloseWith(done) error: %v", err)
			}
			if _, err := right.Recv(200 * time.Millisecond); !errors.Is(err, io.EOF) {
				t.Fatalf("right.Recv(after close) err = %v, want io.EOF", err)
			}
			if _, err := right.TryRecvBatch(64, 65536); !errors.Is(err, io.EOF) {
				t.Fatalf("right.TryRecvBatch(after close) err = %v, want io.EOF", err)
			}
		})
	}
}

func TestEmbeddedHostLifecycleAndWatch(t *testing.T) {
	ctx := context.Background()
	h, err := host.Start(ctx, host.StartOptions{
		Config: map[string]any{
			"id":            "go-host",
			"observability": map[string]any{"mode": "metrics"},
		},
		LocalRuntime: &host.LocalRuntimeSpec{Name: "go"},
	})
	if err != nil {
		t.Fatalf("Start() error: %v", err)
	}
	defer h.Close()

	if h.ID() != "go-host" || h.LocalChannel() == nil {
		t.Fatalf("Start() id=%q localChannel=%v", h.ID(), h.LocalChannel())
	}

	watchCtx, cancelWatch := context.WithCancel(ctx)
	defer cancelWatch()
	events, err := h.Watch(watchCtx, host.WatchOptions{Loader: true, Services: true})
	if err != nil {
		t.Fatalf("Watch() error: %v", err)
	}

	if report, err := h.Reconcile(ctx, host.ReconcileOptions{Rows: []any{}}); err != nil || len(report.Failures) != 0 {
		t.Fatalf("Reconcile() = %+v, %v", report, err)
	}

	select {
	case ev, ok := <-events:
		if !ok || ev.Kind != "loader_changed" {
			t.Fatalf("watch event = %+v (ok=%v), want loader_changed", ev, ok)
		}
	case <-time.After(2 * time.Second):
		t.Fatal("timed out waiting for watch event")
	}

	created, err := h.Edit(ctx, host.EditRequest{
		Action: "create",
		ID:     "grp1",
		Name:   "group",
		Group:  true,
		Config: map[string]any{},
	})
	if err != nil || created.ID == nil || *created.ID != "grp1" {
		t.Fatalf("Edit(create) = %+v, %v", created, err)
	}
	if _, err := h.Edit(ctx, host.EditRequest{Action: "set_disabled", ID: "grp1", Disabled: true}); err != nil {
		t.Fatalf("Edit(set_disabled) error: %v", err)
	}

	entries, err := h.Entries(ctx, "grp1")
	if err != nil || len(entries) != 1 || entries[0].ID != "grp1" || entries[0].Status != "disabled" {
		t.Fatalf("Entries(grp1) = %+v, %v", entries, err)
	}
	if status, err := h.Status(ctx); err != nil || status.Text == "" {
		t.Fatalf("Status() = %+v, %v", status, err)
	}
	diag, err := h.Diagnostics(ctx, host.DiagnosticsOptions{IncludeObservability: true})
	if err != nil || diag.ShuttingDown || diag.Observability == nil || diag.Observability.Mode != "metrics" {
		t.Fatalf("Diagnostics() = %+v, %v", diag, err)
	}
	if chk, err := h.Check(ctx, []any{}); err != nil || !chk.OK {
		t.Fatalf("Check([]) = %+v, %v", chk, err)
	}
	ch, err := h.OpenChannel(ctx, host.OpenChannelOptions{Transport: host.TransportMemory})
	if err != nil || ch.Close() != nil {
		t.Fatalf("OpenChannel() error: %v", err)
	}

	// Cancelling watchCtx cancels the Rust stream via rutis_abort and closes events.
	cancelWatch()
	deadline := time.After(2 * time.Second)
drainWatch:
	for {
		select {
		case _, ok := <-events:
			if !ok {
				break drainWatch
			}
		case <-deadline:
			t.Fatal("watch channel did not close after context cancellation")
		}
	}

	if _, err := h.Edit(ctx, host.EditRequest{Action: "remove", ID: "grp1"}); err != nil {
		t.Fatalf("Edit(remove) error: %v", err)
	}
	if res, err := h.Shutdown(ctx, host.ShutdownOptions{DeadlineMS: 2000}); err != nil || !res.Clean {
		t.Fatalf("Shutdown() = %+v, %v", res, err)
	}
}

func TestFastEventBusAndHostDispatch(t *testing.T) {
	ctx := context.Background()
	h, err := host.Start(ctx, host.StartOptions{
		Config: map[string]any{"id": "go-fast-host"},
	})
	if err != nil {
		t.Fatalf("Start() error: %v", err)
	}
	defer h.Close()

	var emitHits atomic.Int64
	auditID, err := h.OnSync("audit/log", func(payload []byte) ([]byte, bool, error) {
		if bytes.Equal(payload, []byte("token")) {
			emitHits.Add(1)
		}
		return nil, false, nil
	})
	if err != nil || auditID == 0 {
		t.Fatalf("OnSync(audit/log) = %d, %v", auditID, err)
	}

	var bailID atomic.Uint64
	id, err := h.OnSync("auth/check", func(payload []byte) ([]byte, bool, error) {
		if err := h.Emit("audit/log", payload); err != nil {
			return nil, false, err
		}
		if err := h.Off(bailID.Load()); err != nil {
			return nil, false, err
		}
		return append([]byte("ok:"), payload...), true, nil
	})
	if err != nil || id == 0 {
		t.Fatalf("OnSync(auth/check) = %d, %v", id, err)
	}
	bailID.Store(id)

	outBuf := make([]byte, 64)
	n, ok, err := h.BailInto("auth/check", []byte("token"), outBuf)
	if err != nil || !ok || !bytes.Equal(outBuf[:n], []byte("ok:token")) {
		t.Fatalf("BailInto(auth/check) = %q, %v, %v", outBuf[:n], ok, err)
	}

	for range 100 {
		if emitHits.Load() == 1 {
			break
		}
		time.Sleep(5 * time.Millisecond)
	}
	if got := emitHits.Load(); got != 1 {
		t.Fatalf("emitHits = %d, want 1", got)
	}

	if n2, ok2, err := h.BailInto("auth/check", []byte("token"), outBuf); err != nil || ok2 || n2 != 0 {
		t.Fatalf("second BailInto = %d, %v, %v; want 0, false, nil", n2, ok2, err)
	}
	if err := h.Off(auditID); err != nil {
		t.Fatalf("Off(auditID) error: %v", err)
	}

	// Register fast service "kv" and verify Status, CallServiceInto, and JSON Call.
	if err := h.RegisterService("kv", func(method string, payload []byte) ([]byte, error) {
		if method != "echo" {
			return nil, errors.New("unknown method: " + method)
		}
		return append([]byte("kv:"), payload...), nil
	}); err != nil {
		t.Fatalf("RegisterService(kv) error: %v", err)
	}

	status, err := h.Status(ctx)
	if err != nil {
		t.Fatalf("Status() error: %v", err)
	}
	foundKV := false
	for _, svc := range status.Services {
		if svc.Name == "kv" {
			foundKV = true
			break
		}
	}
	if !foundKV {
		t.Fatalf("Status().Services = %+v, missing kv", status.Services)
	}

	if needed, err := h.CallServiceInto("kv", "echo", []byte("ping"), make([]byte, 2)); !errors.Is(err, host.ErrBufferTooSmall) || needed != 7 {
		t.Fatalf("CallServiceInto(tiny) = %d, %v; want 7, ErrBufferTooSmall", needed, err)
	}
	if gotLen, err := h.CallServiceInto("kv", "echo", []byte("ping"), outBuf); err != nil || !bytes.Equal(outBuf[:gotLen], []byte("kv:ping")) {
		t.Fatalf("CallServiceInto(ping) = %q, %v", outBuf[:gotLen], err)
	}

	rawRPC, err := h.Call(ctx, "kv", "echo", "json-arg")
	if err != nil {
		t.Fatalf("Call(kv.echo) error: %v", err)
	}
	var rpcStr string
	if err := json.Unmarshal(rawRPC, &rpcStr); err != nil || rpcStr != `kv:"json-arg"` {
		t.Fatalf("Call(kv.echo) = %q (%v), want %q", rpcStr, err, `kv:"json-arg"`)
	}

	if err := h.UnregisterService("kv"); err != nil {
		t.Fatalf("UnregisterService(kv) error: %v", err)
	}
	if _, err := h.CallServiceInto("kv", "echo", []byte("ping"), outBuf); !errors.Is(err, host.ErrServiceNotFound) {
		t.Fatalf("CallServiceInto(after unregister) err = %v, want ErrServiceNotFound", err)
	}
	if _, err := h.Call(ctx, "kv", "echo", "json-arg"); !errors.Is(err, host.ErrServiceNotFound) {
		t.Fatalf("Call(after unregister) err = %v, want ErrServiceNotFound", err)
	}
	if res, err := h.Shutdown(ctx, host.ShutdownOptions{DeadlineMS: 2000}); err != nil || !res.Clean {
		t.Fatalf("Shutdown() = %+v, %v", res, err)
	}
}
