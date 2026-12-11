// Package host embeds a rutis Host and native binary channels over the C ABI
// exposed by librutis_ffi.
package host

import (
	"encoding/binary"
	"encoding/json"
	"fmt"
	"strconv"
	"time"
)

const (
	// DefaultMaxBatchFrames is the default maximum frame count drained per batch FFI crossing.
	DefaultMaxBatchFrames = 64
	// DefaultMaxBatchBytes is the default maximum byte count drained per batch FFI crossing (8 MiB).
	DefaultMaxBatchBytes = 8 << 20
	// NoTimeout blocks indefinitely on channel receive calls.
	NoTimeout time.Duration = -1
)

// HandleID is an opaque 64-bit handle encoded as a decimal string on JSON wire.
type HandleID uint64

func (h HandleID) MarshalJSON() ([]byte, error) {
	return json.Marshal(strconv.FormatUint(uint64(h), 10))
}

func (h *HandleID) UnmarshalJSON(data []byte) error {
	if len(data) >= 2 && data[0] == '"' && data[len(data)-1] == '"' {
		var s string
		if err := json.Unmarshal(data, &s); err != nil {
			return err
		}
		v, err := strconv.ParseUint(s, 10, 64)
		if err != nil {
			return err
		}
		*h = HandleID(v)
		return nil
	}
	var v uint64
	if err := json.Unmarshal(data, &v); err != nil {
		return err
	}
	*h = HandleID(v)
	return nil
}

// TransportKind selects the backing transport for paired channels.
type TransportKind string

const (
	TransportMemory TransportKind = "memory"
	TransportSHM    TransportKind = "shm"
)

// PackBatch packs frames into contiguous [u32_le len][bytes]... format.
func PackBatch(frames [][]byte) []byte {
	total := 0
	for _, f := range frames {
		total += 4 + len(f)
	}
	out := make([]byte, total)
	pos := 0
	for _, f := range frames {
		binary.LittleEndian.PutUint32(out[pos:pos+4], uint32(len(f)))
		pos += 4
		copy(out[pos:pos+len(f)], f)
		pos += len(f)
	}
	return out
}

// UnpackBatch unpacks a [u32_le len][bytes]... buffer into slices aliasing packed.
func UnpackBatch(packed []byte) ([][]byte, error) {
	var out [][]byte
	pos := 0
	for pos < len(packed) {
		if len(packed)-pos < 4 {
			return nil, &RutisError{
				Code:    ErrCodeInvalidParams,
				Kind:    "invalid_params",
				Message: "truncated u32 frame header in packed batch",
			}
		}
		n := uint64(binary.LittleEndian.Uint32(packed[pos : pos+4]))
		pos += 4
		if uint64(len(packed)-pos) < n {
			return nil, &RutisError{
				Code:    ErrCodeInvalidParams,
				Kind:    "invalid_params",
				Message: fmt.Sprintf("truncated frame payload in packed batch: expected %d bytes, remaining %d", n, len(packed)-pos),
			}
		}
		end := pos + int(n)
		out = append(out, packed[pos:end])
		pos = end
	}
	return out, nil
}

// EventHandler handles synchronous in-process EventBus callbacks.
// Return handled=false (with err=nil) to pass to the next listener.
type EventHandler func(payload []byte) (result []byte, handled bool, err error)

// ServiceHandler handles in-process HostDispatch service calls.
type ServiceHandler func(method string, payload []byte) ([]byte, error)

// PingResult holds metadata returned by system.ping.
type PingResult struct {
	ABIVersion     uint32 `json:"abiVersion"`
	OpsVersion     string `json:"opsVersion"`
	ManifestDigest string `json:"manifestDigest"`
}

// LocalRuntimeSpec configures an embedded in-process language runtime.
type LocalRuntimeSpec struct {
	Name       string `json:"name"`
	Anchor     string `json:"anchor,omitempty"`
	NPMDefault bool   `json:"npmDefault,omitempty"`
}

// StartOptions configures Host startup.
type StartOptions struct {
	Config          any               `json:"config,omitempty"`
	ConfigPath      string            `json:"configPath,omitempty"`
	LocalRuntime    *LocalRuntimeSpec `json:"localRuntime,omitempty"`
	Transport       TransportKind     `json:"transport,omitempty"`
	SHMRingCapacity int               `json:"shmRingCapacity,omitempty"`
	PersistEdits    bool              `json:"persistEdits,omitempty"`
}

// BoundListener describes a bound network listener reported by Host startup.
type BoundListener struct {
	Name    string `json:"name"`
	Address string `json:"address"`
}

// WaitReadyOptions configures Host.WaitReady.
type WaitReadyOptions struct {
	TimeoutMS *uint64 `json:"timeoutMs,omitempty"`
}

// Layer defines one named configuration patch layer for Host.Reconcile.
type Layer struct {
	Name    string `json:"name"`
	Patches []any  `json:"patches"`
}

// ReconcileOptions configures Host.Reconcile.
type ReconcileOptions struct {
	Rows          []any   `json:"rows,omitempty"`
	Layers        []Layer `json:"layers,omitempty"`
	EditableLayer string  `json:"editableLayer,omitempty"`
}

// Failure describes a row load failure in a reconcile report.
type Failure struct {
	ID    string `json:"id"`
	Error string `json:"error"`
}

// ReconcileReport summarizes the result of Host.Reconcile or reload edits.
type ReconcileReport struct {
	Warnings    []string  `json:"warnings"`
	Issues      []string  `json:"issues"`
	NewFailures []Failure `json:"newFailures"`
	Failures    []Failure `json:"failures"`
}

// EditRequest describes an imperative Host.Edit mutation.
type EditRequest struct {
	Action    string
	ID        string
	Name      string
	Config    any
	Group     bool
	Instanced bool
	Disabled  bool
	Inject    []string
	Isolate   map[string]any
	Parent    *string
	Position  *int
	TimeoutMS *uint64
}

func (r EditRequest) MarshalJSON() ([]byte, error) {
	m := map[string]any{"action": r.Action}
	switch r.Action {
	case "create":
		if r.ID != "" {
			m["id"] = r.ID
		}
		m["name"] = r.Name
		if r.Config != nil {
			m["config"] = r.Config
		}
		if r.Group {
			m["group"] = true
		}
		if r.Instanced {
			m["instanced"] = true
		}
		if r.Disabled {
			m["disabled"] = true
		}
		if len(r.Inject) > 0 {
			m["inject"] = r.Inject
		}
		if len(r.Isolate) > 0 {
			m["isolate"] = r.Isolate
		}
		if r.Parent != nil {
			m["parent"] = *r.Parent
		}
		if r.Position != nil {
			m["position"] = *r.Position
		}
	case "update":
		m["id"] = r.ID
		m["config"] = r.Config
	case "set_disabled":
		m["id"] = r.ID
		m["disabled"] = r.Disabled
	case "set_inject":
		m["id"] = r.ID
		inject := r.Inject
		if inject == nil {
			inject = []string{}
		}
		m["inject"] = inject
	case "set_isolate":
		m["id"] = r.ID
		isolate := r.Isolate
		if isolate == nil {
			isolate = map[string]any{}
		}
		m["isolate"] = isolate
	case "rename_module":
		m["id"] = r.ID
		m["name"] = r.Name
	case "move_to":
		m["id"] = r.ID
		if r.Parent != nil {
			m["parent"] = *r.Parent
		}
		if r.Position != nil {
			m["position"] = *r.Position
		}
	case "remove", "reload_row":
		m["id"] = r.ID
		if r.TimeoutMS != nil {
			m["timeout_ms"] = *r.TimeoutMS
		}
	default:
		if r.ID != "" {
			m["id"] = r.ID
		}
	}
	return json.Marshal(m)
}

// EditResult is returned by Host.Edit.
type EditResult struct {
	ID     *string          `json:"id"`
	Report *ReconcileReport `json:"report"`
}

// ReloadResult is returned by Host.Reload.
type ReloadResult struct {
	Rows     int      `json:"rows"`
	Stopped  []string `json:"stopped"`
	Warnings []string `json:"warnings"`
}

// StatusRow describes one loader row in HostStatus.
type StatusRow struct {
	ID       string  `json:"id"`
	Instance *string `json:"instance"`
	State    string  `json:"state"`
	Reason   *string `json:"reason"`
}

// StatusService describes one provided service in HostStatus.
type StatusService struct {
	Name     string  `json:"name"`
	Provider *string `json:"provider"`
}

// StatusRuntime describes one language runtime in HostStatus.
type StatusRuntime struct {
	Name   string  `json:"name"`
	State  string  `json:"state"`
	Reason *string `json:"reason"`
	PID    *uint32 `json:"pid"`
}

// StatusCall describes an active RPC call in HostStatus.
type StatusCall struct {
	From      *string `json:"from"`
	To        *string `json:"to"`
	Service   string  `json:"service"`
	Method    string  `json:"method"`
	ElapsedMS uint64  `json:"elapsedMs"`
}

// HostStatus holds structured and formatted status for a Host.
type HostStatus struct {
	Text     string          `json:"text"`
	Rows     []StatusRow     `json:"rows"`
	Services []StatusService `json:"services"`
	Runtimes []StatusRuntime `json:"runtimes"`
	Calls    []StatusCall    `json:"calls"`
}

// EntryInfo describes one composed loader entry returned by Host.Entries.
type EntryInfo struct {
	ID       string          `json:"id"`
	Parent   *string         `json:"parent"`
	Status   string          `json:"status"`
	Error    *string         `json:"error"`
	Rejected *string         `json:"rejected"`
	Options  json.RawMessage `json:"options"`
	Schema   json.RawMessage `json:"schema"`
	Meta     json.RawMessage `json:"meta"`
}

// DiagnosticsOptions configures Host.Diagnostics.
type DiagnosticsOptions struct {
	IncludeObservability bool `json:"includeObservability,omitempty"`
	IncludeSites         bool `json:"includeSites,omitempty"`
}

// ObservabilitySummary reports metrics and sampling counts from Host.Diagnostics.
type ObservabilitySummary struct {
	Mode         string `json:"mode"`
	MetricsCount int    `json:"metricsCount"`
	SamplesCount int    `json:"samplesCount"`
	SitesCount   int    `json:"sitesCount"`
}

// DiagnosticsResult is returned by Host.Diagnostics.
type DiagnosticsResult struct {
	ShuttingDown    bool                  `json:"shuttingDown"`
	Text            string                `json:"text"`
	PluginCount     int                   `json:"pluginCount"`
	BindingCount    int                   `json:"bindingCount"`
	BacklogCount    int                   `json:"backlogCount"`
	RowDependencies map[string][]string   `json:"rowDependencies"`
	Observability   *ObservabilitySummary `json:"observability"`
}

// RowCheck describes validation status for a single row in CheckReport.
type RowCheck struct {
	ID       string   `json:"id"`
	Name     string   `json:"name"`
	Status   string   `json:"status"`
	Error    *string  `json:"error"`
	Warnings []string `json:"warnings"`
}

// CheckReport is returned by Host.Check.
type CheckReport struct {
	OK     bool       `json:"ok"`
	Rows   []RowCheck `json:"rows"`
	Issues []string   `json:"issues"`
}

// OpenChannelOptions configures Host.OpenChannel.
type OpenChannelOptions struct {
	Transport       TransportKind `json:"transport,omitempty"`
	SHMRingCapacity int           `json:"shmRingCapacity,omitempty"`
}

// WatchOptions selects event categories for Host.Watch.
// A zero WatchOptions defaults to Loader=true and Errors=true.
type WatchOptions struct {
	Loader   bool `json:"loader"`
	Services bool `json:"services"`
	Fibers   bool `json:"fibers"`
	Errors   bool `json:"errors"`
}

// WatchEvent is a single event received from Host.Watch.
type WatchEvent struct {
	Seq      uint64          `json:"seq"`
	Kind     string          `json:"kind"`
	Detail   json.RawMessage `json:"detail,omitempty"`
	Key      string          `json:"key,omitempty"`
	Change   string          `json:"change,omitempty"`
	PluginID uint64          `json:"plugin_id,omitempty"`
	From     string          `json:"from,omitempty"`
	To       string          `json:"to,omitempty"`
	Message  string          `json:"message,omitempty"`
	RawData  json.RawMessage `json:"-"`
	Err      error           `json:"-"`
}

// ShutdownOptions configures Host.Shutdown.
type ShutdownOptions struct {
	DeadlineMS    uint64 `json:"deadlineMs,omitempty"`
	KillProcesses bool   `json:"killProcesses,omitempty"`
}

// ShutdownResult is returned by Host.Shutdown.
type ShutdownResult struct {
	Clean        bool     `json:"clean"`
	Unfinished   *string  `json:"unfinished"`
	StillRunning []string `json:"stillRunning"`
	Waiting      int      `json:"waiting"`
}
