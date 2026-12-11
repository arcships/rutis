//go:build !cgo || windows

package host

import "errors"

// ErrUnsupportedPlatform is returned when building without cgo or on Windows,
// where the native librutis_ffi cgo binding is not compiled.
var ErrUnsupportedPlatform = errors.New("rutis/host requires cgo on darwin or linux")
