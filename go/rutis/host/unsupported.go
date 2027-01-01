//go:build !cgo || (windows && !rutis_cpp)

package host

import "errors"

// ErrUnsupportedPlatform is returned when building without cgo or on Windows,
// when the native librutis_ffi cgo binding is not enabled.
var ErrUnsupportedPlatform = errors.New("rutis/host requires cgo on darwin or linux, or cgo with -tags rutis_cpp on windows")
