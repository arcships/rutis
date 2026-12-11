package host

import (
	"encoding/json"
	"fmt"
)

// Structured numeric error codes from rutis_ffi.h.
const (
	ErrCodeInvalidOp       uint32 = 1001
	ErrCodeInvalidParams   uint32 = 1002
	ErrCodeInvalidHandle   uint32 = 1003
	ErrCodeModeMismatch    uint32 = 1004
	ErrCodeAborted         uint32 = 1005
	ErrCodeConfigInvalid   uint32 = 2001
	ErrCodeHostStartFailed uint32 = 2002
	ErrCodeReconcileFailed uint32 = 2003
	ErrCodeEditFailed      uint32 = 2004
	ErrCodeReloadRefused   uint32 = 2005
	ErrCodeShutdownTimeout uint32 = 2006
	ErrCodeHostClosed      uint32 = 2007
	ErrCodeServiceNotFound uint32 = 3001
	ErrCodeNoMethod        uint32 = 3002
	ErrCodeBadArgument     uint32 = 3003
	ErrCodeRemoteThrown    uint32 = 3004
	ErrCodeReentrantCall   uint32 = 3005
	ErrCodeBufferTooSmall  uint32 = 3006
	ErrCodeChannelClosed   uint32 = 4001
	ErrCodeChannelRejected uint32 = 4002
	ErrCodeHandshakeFailed uint32 = 4003
	ErrCodeSHMFailed       uint32 = 4004
	ErrCodeRecvTimeout     uint32 = 4005
	ErrCodeInternalPanic   uint32 = 5001
	ErrCodeInternalError   uint32 = 5002
)

// Sentinel errors matched with errors.Is against *RutisError values.
var (
	ErrInvalidOp       = &RutisError{Code: ErrCodeInvalidOp, Kind: "invalid_op"}
	ErrInvalidParams   = &RutisError{Code: ErrCodeInvalidParams, Kind: "invalid_params"}
	ErrInvalidHandle   = &RutisError{Code: ErrCodeInvalidHandle, Kind: "invalid_handle"}
	ErrModeMismatch    = &RutisError{Code: ErrCodeModeMismatch, Kind: "mode_mismatch"}
	ErrAborted         = &RutisError{Code: ErrCodeAborted, Kind: "aborted"}
	ErrConfigInvalid   = &RutisError{Code: ErrCodeConfigInvalid, Kind: "config_invalid"}
	ErrHostStartFailed = &RutisError{Code: ErrCodeHostStartFailed, Kind: "host_start_failed"}
	ErrReconcileFailed = &RutisError{Code: ErrCodeReconcileFailed, Kind: "reconcile_failed"}
	ErrEditFailed      = &RutisError{Code: ErrCodeEditFailed, Kind: "edit_failed"}
	ErrReloadRefused   = &RutisError{Code: ErrCodeReloadRefused, Kind: "reload_refused"}
	ErrShutdownTimeout = &RutisError{Code: ErrCodeShutdownTimeout, Kind: "shutdown_timeout"}
	ErrHostClosed      = &RutisError{Code: ErrCodeHostClosed, Kind: "host_closed"}
	ErrServiceNotFound = &RutisError{Code: ErrCodeServiceNotFound, Kind: "service_not_found"}
	ErrNoMethod        = &RutisError{Code: ErrCodeNoMethod, Kind: "no_method"}
	ErrBadArgument     = &RutisError{Code: ErrCodeBadArgument, Kind: "bad_argument"}
	ErrRemoteThrown    = &RutisError{Code: ErrCodeRemoteThrown, Kind: "remote_thrown"}
	ErrReentrantCall   = &RutisError{Code: ErrCodeReentrantCall, Kind: "reentrant_call"}
	ErrBufferTooSmall  = &RutisError{Code: ErrCodeBufferTooSmall, Kind: "buffer_too_small"}
	ErrChannelClosed   = &RutisError{Code: ErrCodeChannelClosed, Kind: "channel_closed"}
	ErrChannelRejected = &RutisError{Code: ErrCodeChannelRejected, Kind: "channel_rejected"}
	ErrHandshakeFailed = &RutisError{Code: ErrCodeHandshakeFailed, Kind: "handshake_failed"}
	ErrSHMFailed       = &RutisError{Code: ErrCodeSHMFailed, Kind: "shm_failed"}
	ErrRecvTimeout     = &RutisError{Code: ErrCodeRecvTimeout, Kind: "recv_timeout"}
	ErrInternalPanic   = &RutisError{Code: ErrCodeInternalPanic, Kind: "internal_panic"}
	ErrInternalError   = &RutisError{Code: ErrCodeInternalError, Kind: "internal_error"}
)

// RutisError represents a structured per-call FFI error envelope.
type RutisError struct {
	Code      uint32          `json:"code"`
	Kind      string          `json:"kind"`
	Message   string          `json:"message"`
	Retryable bool            `json:"retryable"`
	Details   json.RawMessage `json:"details,omitempty"`
	RawJSON   string          `json:"-"`
}

func (e *RutisError) Error() string {
	if e == nil {
		return "<nil>"
	}
	if e.Kind != "" {
		return fmt.Sprintf("rutis[%d %s]: %s", e.Code, e.Kind, e.Message)
	}
	return fmt.Sprintf("rutis[%d]: %s", e.Code, e.Message)
}

// Is matches sentinel *RutisError values by numeric error code.
func (e *RutisError) Is(target error) bool {
	t, ok := target.(*RutisError)
	if !ok || e == nil || t == nil {
		return false
	}
	return t.Code != 0 && e.Code == t.Code
}
