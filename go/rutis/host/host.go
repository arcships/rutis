//go:build cgo && (darwin || linux || (windows && rutis_cpp))

package host

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"runtime"
	"runtime/cgo"
	"sync"
	"sync/atomic"
)

type eventRegistration struct {
	slot   *eventSlot
	handle cgo.Handle
}

type serviceRegistration struct {
	slot   *serviceSlot
	handle cgo.Handle
}

// Host owns an embedded rutis Host instance managed over the C ABI.
type Host struct {
	id           atomic.Uint64
	hostID       string
	localChannel *Channel
	listening    []BoundListener
	warnings     []string
	shutdownDone atomic.Bool
	closeOnce    sync.Once

	cbMu           sync.Mutex
	eventHandles   map[uint64]eventRegistration
	retiredHandles []cgo.Handle
	serviceHandles map[string]serviceRegistration
}

// Start launches an embedded rutis Host and optional in-process local runtime channel.
func Start(ctx context.Context, opts StartOptions) (*Host, error) {
	var resp struct {
		Host         HandleID        `json:"host"`
		LocalChannel *HandleID       `json:"localChannel"`
		ID           string          `json:"id"`
		Listening    []BoundListener `json:"listening"`
		Warnings     []string        `json:"warnings"`
	}
	if err := callJSON(ctx, 0, "host.start", opts, &resp); err != nil {
		return nil, err
	}
	h := &Host{
		hostID:         resp.ID,
		listening:      resp.Listening,
		warnings:       resp.Warnings,
		eventHandles:   make(map[uint64]eventRegistration),
		serviceHandles: make(map[string]serviceRegistration),
	}
	h.id.Store(uint64(resp.Host))
	if resp.LocalChannel != nil {
		h.localChannel = newChannel(uint64(*resp.LocalChannel))
	}
	runtime.SetFinalizer(h, (*Host).finalize)
	return h, nil
}

// Handle returns the underlying numeric FFI handle ID (0 after Close).
func (h *Host) Handle() uint64 { return h.id.Load() }

// ID returns the configured Host identifier.
func (h *Host) ID() string { return h.hostID }

// LocalChannel returns the paired in-process runtime channel when LocalRuntime was configured.
func (h *Host) LocalChannel() *Channel { return h.localChannel }

// Listening returns bound network listeners reported at startup.
func (h *Host) Listening() []BoundListener { return h.listening }

// Warnings returns configuration warnings reported at startup.
func (h *Host) Warnings() []string { return h.warnings }

func (h *Host) activeID() (uint64, error) {
	id := h.id.Load()
	if id == 0 {
		return 0, ErrHostClosed
	}
	return id, nil
}

// WaitReady waits until every configured and in-process runtime has greeted and released its rows.
func (h *Host) WaitReady(ctx context.Context, opts WaitReadyOptions) (bool, error) {
	id, err := h.activeID()
	if err != nil {
		return false, err
	}
	var resp struct {
		Ready bool `json:"ready"`
	}
	err = callJSON(ctx, id, "host.waitReady", opts, &resp)
	runtime.KeepAlive(h)
	return resp.Ready, err
}

// Reconcile applies desired row layers to the running Host.
func (h *Host) Reconcile(ctx context.Context, opts ReconcileOptions) (*ReconcileReport, error) {
	id, err := h.activeID()
	if err != nil {
		return nil, err
	}
	var resp ReconcileReport
	err = callJSON(ctx, id, "host.reconcile", opts, &resp)
	runtime.KeepAlive(h)
	if err != nil {
		return nil, err
	}
	return &resp, nil
}

// Edit applies an imperative row edit to the running Host.
func (h *Host) Edit(ctx context.Context, req EditRequest) (*EditResult, error) {
	id, err := h.activeID()
	if err != nil {
		return nil, err
	}
	var resp EditResult
	err = callJSON(ctx, id, "host.edit", req, &resp)
	runtime.KeepAlive(h)
	if err != nil {
		return nil, err
	}
	return &resp, nil
}

// Reload atomically validates and reloads a full Host configuration.
func (h *Host) Reload(ctx context.Context, config any) (*ReloadResult, error) {
	id, err := h.activeID()
	if err != nil {
		return nil, err
	}
	req := struct {
		Config any `json:"config"`
	}{Config: config}
	var resp ReloadResult
	err = callJSON(ctx, id, "host.reload", req, &resp)
	runtime.KeepAlive(h)
	if err != nil {
		return nil, err
	}
	return &resp, nil
}

// Status returns structured and formatted status of rows, services, runtimes, and calls.
func (h *Host) Status(ctx context.Context) (*HostStatus, error) {
	id, err := h.activeID()
	if err != nil {
		return nil, err
	}
	var resp HostStatus
	err = callJSON(ctx, id, "host.status", nil, &resp)
	runtime.KeepAlive(h)
	if err != nil {
		return nil, err
	}
	return &resp, nil
}

// Entries returns composed loader entries. Pass an empty id to fetch all entries.
func (h *Host) Entries(ctx context.Context, entryID string) ([]EntryInfo, error) {
	id, err := h.activeID()
	if err != nil {
		return nil, err
	}
	var req any
	if entryID != "" {
		req = struct {
			ID string `json:"id"`
		}{ID: entryID}
	}
	var resp struct {
		Entries []EntryInfo `json:"entries"`
	}
	err = callJSON(ctx, id, "host.entries", req, &resp)
	runtime.KeepAlive(h)
	if err != nil {
		return nil, err
	}
	return resp.Entries, nil
}

// Diagnostics collects kernel fiber/service diagnostics and row dependencies.
func (h *Host) Diagnostics(ctx context.Context, opts DiagnosticsOptions) (*DiagnosticsResult, error) {
	id, err := h.activeID()
	if err != nil {
		return nil, err
	}
	var resp DiagnosticsResult
	err = callJSON(ctx, id, "host.diagnostics", opts, &resp)
	runtime.KeepAlive(h)
	if err != nil {
		return nil, err
	}
	return &resp, nil
}

// Check dry-run validates rows, dependencies, cycles, and service clashes.
func (h *Host) Check(ctx context.Context, rows []any) (*CheckReport, error) {
	id, err := h.activeID()
	if err != nil {
		return nil, err
	}
	if rows == nil {
		rows = []any{}
	}
	req := struct {
		Rows []any `json:"rows"`
	}{Rows: rows}
	var resp CheckReport
	err = callJSON(ctx, id, "host.check", req, &resp)
	runtime.KeepAlive(h)
	if err != nil {
		return nil, err
	}
	return &resp, nil
}

// OpenChannel opens a new memory or shared-memory Session channel directly into this Host.
func (h *Host) OpenChannel(ctx context.Context, opts OpenChannelOptions) (*Channel, error) {
	id, err := h.activeID()
	if err != nil {
		return nil, err
	}
	var resp struct {
		Channel HandleID `json:"channel"`
	}
	err = callJSON(ctx, id, "host.openChannel", opts, &resp)
	runtime.KeepAlive(h)
	if err != nil {
		return nil, err
	}
	return newChannel(uint64(resp.Channel)), nil
}

// Call invokes a method on any service provided to the Host via JSON control-plane RPC.
func (h *Host) Call(ctx context.Context, service, method string, args ...any) (json.RawMessage, error) {
	id, err := h.activeID()
	if err != nil {
		return nil, err
	}
	if args == nil {
		args = []any{}
	}
	req := struct {
		Service string `json:"service"`
		Method  string `json:"method"`
		Args    []any  `json:"args"`
	}{
		Service: service,
		Method:  method,
		Args:    args,
	}
	var resp struct {
		Result json.RawMessage `json:"result"`
	}
	err = callJSON(ctx, id, "host.call", req, &resp)
	runtime.KeepAlive(h)
	if err != nil {
		return nil, err
	}
	return resp.Result, nil
}

// Watch subscribes to live Host lifecycle events and streams them over the returned channel.
// Cancelling ctx triggers rutis_abort on the stream's Abort handle and closes the channel.
func (h *Host) Watch(ctx context.Context, opts WatchOptions) (<-chan WatchEvent, error) {
	if ctx == nil {
		ctx = context.Background()
	}
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	id, err := h.activeID()
	if err != nil {
		return nil, err
	}
	if !opts.Loader && !opts.Services && !opts.Fibers && !opts.Errors {
		opts.Loader = true
		opts.Errors = true
	}

	abort, err := newAbortHandle()
	if err != nil {
		return nil, err
	}
	payload, err := json.Marshal(opts)
	if err != nil {
		abort.Close()
		return nil, err
	}
	paramsJSON := injectAbortJSON(string(payload), abort.id)

	stream, err := streamOpen(id, "host.watch", paramsJSON)
	if err != nil {
		abort.Close()
		return nil, err
	}

	stopCancel := context.AfterFunc(ctx, abort.Cancel)
	out := make(chan WatchEvent, 16)

	go func() {
		defer func() {
			stopCancel()
			streamFree(stream)
			abort.Close()
			close(out)
			runtime.KeepAlive(h)
		}()

		for {
			raw, ok, nextErr := streamNext(stream, NoTimeout)
			if nextErr != nil {
				sendWatchEvent(ctx, out, WatchEvent{Kind: "error", Err: nextErr})
				return
			}
			if !ok {
				return
			}
			ev, done := decodeWatchFrame(raw)
			if done {
				if ev.Err != nil {
					sendWatchEvent(ctx, out, ev)
				}
				return
			}
			if !sendWatchEvent(ctx, out, ev) {
				return
			}
		}
	}()

	return out, nil
}

func sendWatchEvent(ctx context.Context, out chan<- WatchEvent, ev WatchEvent) bool {
	select {
	case out <- ev:
		return true
	case <-ctx.Done():
		return false
	}
}

func decodeWatchFrame(raw string) (WatchEvent, bool) {
	var frame struct {
		Type    string          `json:"type"`
		Seq     uint64          `json:"seq"`
		Data    json.RawMessage `json:"data"`
		Outcome string          `json:"outcome"`
		Error   *RutisError     `json:"error"`
	}
	if err := json.Unmarshal([]byte(raw), &frame); err != nil {
		return WatchEvent{Kind: "error", Err: fmt.Errorf("decode watch frame: %w", err)}, true
	}
	if frame.Type == "end" {
		if frame.Outcome == "errored" && frame.Error != nil {
			frame.Error.RawJSON = raw
			return WatchEvent{Seq: frame.Seq, Kind: "error", Err: frame.Error}, true
		}
		return WatchEvent{Seq: frame.Seq}, true
	}
	ev := WatchEvent{Seq: frame.Seq, RawData: frame.Data}
	if len(frame.Data) > 0 {
		_ = json.Unmarshal(frame.Data, &ev)
		ev.Seq = frame.Seq
		ev.RawData = frame.Data
	}
	return ev, false
}

// Shutdown gracefully unloads all rows and runtimes within the requested deadline.
func (h *Host) Shutdown(ctx context.Context, opts ShutdownOptions) (*ShutdownResult, error) {
	id, err := h.activeID()
	if err != nil {
		return nil, err
	}
	var resp ShutdownResult
	err = callJSON(ctx, id, "host.shutdown", opts, &resp)
	runtime.KeepAlive(h)
	if err != nil {
		return nil, err
	}
	if resp.Clean || opts.KillProcesses {
		h.shutdownDone.Store(true)
	}
	return &resp, nil
}

// Close shuts down the Host if not already shut down, drops its FFI handle,
// closes any owned LocalChannel, and releases all cgo callback handles idempotently.
func (h *Host) Close() error {
	var closeErr error
	h.closeOnce.Do(func() {
		runtime.SetFinalizer(h, nil)
		if h.localChannel != nil {
			if err := h.localChannel.Close(); err != nil && !errors.Is(err, ErrInvalidHandle) {
				closeErr = err
			}
		}
		id := h.id.Swap(0)
		if id != 0 {
			if !h.shutdownDone.Swap(true) {
				_, _ = rawCallDirect(id, "host.shutdown", `{"deadlineMs":5000,"killProcesses":true}`)
			}
			dropHandle(id)
		}
		h.releaseCallbacks()
	})
	return closeErr
}

func (h *Host) finalize() {
	_ = h.Close()
}
