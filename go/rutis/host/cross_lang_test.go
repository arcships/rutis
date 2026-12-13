//go:build cgo && (darwin || linux)

package host

import (
	"context"
	"encoding/json"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"syscall"
	"testing"
	"time"
)

func repoRootFromGoHost(t *testing.T) string {
	t.Helper()
	_, file, _, ok := runtime.Caller(0)
	if !ok {
		t.Fatal("runtime.Caller failed")
	}
	return filepath.Clean(filepath.Join(filepath.Dir(file), "..", "..", ".."))
}

func findPython312() string {
	candidates := []string{"python3.12", "python3", "/opt/homebrew/bin/python3.12"}
	for _, cand := range candidates {
		path, err := exec.LookPath(cand)
		if err != nil {
			continue
		}
		if err := exec.Command(path, "-c", "import sys; raise SystemExit(0 if sys.version_info >= (3, 12) else 1)").Run(); err == nil {
			return path
		}
	}
	return ""
}

// TestCrossLanguageGoHostLoadsBunAndPythonPlugins proves a Go-hosted embedded
// rutis Host can load plugins written in BOTH Bun (TypeScript) and Python,
// inject a native Go service into both, and execute a 3-language call chain:
// Go Host -> Python plugin -> Bun plugin -> Go Host native service -> Go Host.
func TestCrossLanguageGoHostLoadsBunAndPythonPlugins(t *testing.T) {
	bunPath, err := exec.LookPath("bun")
	if err != nil {
		t.Skip("bun not installed")
	}
	py312 := findPython312()
	if py312 == "" {
		t.Skip("python >= 3.12 not installed")
	}

	repo := repoRootFromGoHost(t)
	tmp := t.TempDir()

	// Write a minimal Python plugin that injects Bun's "greeter" and Go Host's "clock".
	pyPlugin := `
inject = ["greeter", "clock"]

class Summary:
    def __init__(self, greeter, clock):
        self.greeter = greeter
        self.clock = clock

    def report(self, who):
        msg = self.greeter.hello(who)
        return f"[py@{self.clock.now()}] {msg}"

provides = {"summary": Summary}

def apply(ctx, config):
    ctx.provide("summary", Summary(ctx.use("greeter"), ctx.use("clock")))
`
	if err := os.WriteFile(filepath.Join(tmp, "summary_plugin.py"), []byte(pyPlugin), 0o644); err != nil {
		t.Fatal(err)
	}
	t.Setenv("PYTHONPATH", filepath.Join(repo, "python", "rutis"))

	bunGreeter := filepath.Join(repo, "bun", "rutis-bun", "test", "fixtures", "sdk", "greeter.ts")
	bunRuntime := filepath.Join(repo, "bun", "rutis-bun")

	ctx, cancel := context.WithTimeout(context.Background(), 25*time.Second)
	defer cancel()

	h, err := Start(ctx, StartOptions{
		Config: map[string]any{
			"id": "go-cross-lang-host",
			"runtimes": map[string]any{
				"bun": map[string]any{
					"project": tmp,
					"runtime": bunRuntime,
					"program": bunPath,
				},
				"py": map[string]any{
					"project": tmp,
					"python":  py312,
				},
			},
			"rows": []map[string]any{
				{"id": "bun-greeter", "name": "bun:" + bunGreeter},
				{"id": "py-summary", "name": "py:summary_plugin"},
			},
		},
	})
	if err != nil {
		t.Fatalf("Start cross-language Go Host: %v", err)
	}
	defer func() {
		_, _ = h.Shutdown(context.Background(), ShutdownOptions{DeadlineMS: 5000, KillProcesses: true})
		_ = h.Close()
	}()

	// Register Go native service "clock" with explicit method ["now"] so Bun & Python
	// plugins receive its proxy via `hosts.provide` and satisfy `inject: ["clock"]`.
	if err := h.RegisterServiceWithMethods("clock", []string{"now"}, func(method string, _ []byte) ([]byte, error) {
		if method == "now" {
			return []byte("2026-12-11T19:00Z"), nil
		}
		return nil, ErrNoMethod
	}); err != nil {
		t.Fatalf("RegisterServiceWithMethods(clock): %v", err)
	}

	waitMS := uint64(20000)
	if _, err := h.WaitReady(ctx, WaitReadyOptions{TimeoutMS: &waitMS}); err != nil {
		st, _ := h.Status(context.Background())
		t.Fatalf("WaitReady failed: %v (status=%+v)", err, st)
	}

	// 1) Go Host -> Bun plugin -> Go Host native service "clock".
	bunRes, err := h.Call(ctx, "greeter", "hello", []any{"GoHost"})
	if err != nil {
		t.Fatalf("Call(greeter.hello): %v", err)
	}
	var bunText string
	if err := json.Unmarshal(bunRes, &bunText); err != nil {
		t.Fatalf("unmarshal greeter.hello: %v (%s)", err, string(bunRes))
	}
	if bunText != "Hello, GoHost at 2026-12-11T19:00Z" {
		t.Fatalf("unexpected Bun response: %q", bunText)
	}

	// 2) 3-language chain: Go Host -> Python plugin -> Bun plugin -> Go Host native "clock".
	pyRes, err := h.Call(ctx, "summary", "report", []any{"CrossLang"})
	if err != nil {
		t.Fatalf("Call(summary.report): %v", err)
	}
	var pyText string
	if err := json.Unmarshal(pyRes, &pyText); err != nil {
		t.Fatalf("unmarshal summary.report: %v (%s)", err, string(pyRes))
	}
	want := "[py@2026-12-11T19:00Z] Hello, CrossLang at 2026-12-11T19:00Z"
	if pyText != want {
		t.Fatalf("unexpected 3-language response: got %q, want %q", pyText, want)
	}
}

func pidAlive(pid int) bool {
	err := syscall.Kill(pid, 0)
	return err == nil || err == syscall.EPERM
}

// TestCloseWithoutShutdownTerminatesRuntimeProcess verifies releasing a Go Host
// via Close() without calling Shutdown() terminates spawned runtime subprocesses.
func TestCloseWithoutShutdownTerminatesRuntimeProcess(t *testing.T) {
	repo := repoRootFromGoHost(t)
	tmp := t.TempDir()

	var rtName string
	var runtimes map[string]any
	if py312 := findPython312(); py312 != "" {
		t.Setenv("PYTHONPATH", filepath.Join(repo, "python", "rutis"))
		rtName = "py"
		runtimes = map[string]any{
			"py": map[string]any{"project": tmp, "python": py312},
		}
	} else if bunPath, err := exec.LookPath("bun"); err == nil {
		rtName = "bun"
		runtimes = map[string]any{
			"bun": map[string]any{
				"project": tmp,
				"runtime": filepath.Join(repo, "bun", "rutis-bun"),
				"program": bunPath,
			},
		}
	} else {
		t.Skip("neither python >= 3.12 nor bun is installed")
	}

	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
	defer cancel()

	h, err := Start(ctx, StartOptions{
		Config: map[string]any{
			"id":       "go-close-without-shutdown",
			"runtimes": runtimes,
		},
	})
	if err != nil {
		t.Fatalf("Start: %v", err)
	}
	waitMS := uint64(15000)
	if _, err := h.WaitReady(ctx, WaitReadyOptions{TimeoutMS: &waitMS}); err != nil {
		_ = h.Close()
		t.Fatalf("WaitReady: %v", err)
	}
	st, err := h.Status(ctx)
	if err != nil {
		_ = h.Close()
		t.Fatalf("Status: %v", err)
	}
	var pid int
	for _, rt := range st.Runtimes {
		if rt.Name == rtName && rt.PID != nil {
			pid = int(*rt.PID)
			break
		}
	}
	if pid <= 0 {
		_ = h.Close()
		t.Fatalf("expected live %s runtime pid in status: %+v", rtName, st.Runtimes)
	}
	if !pidAlive(pid) {
		_ = h.Close()
		t.Fatalf("%s runtime pid %d not alive before Close()", rtName, pid)
	}

	// Release without calling h.Shutdown().
	if err := h.Close(); err != nil {
		t.Fatalf("Close: %v", err)
	}
	if pidAlive(pid) {
		t.Fatalf("%s runtime pid %d leaked after Close() without Shutdown()", rtName, pid)
	}
}
