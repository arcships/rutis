package main

import (
	"context"
	"fmt"
	"os"
	"strings"
	"time"

	"github.com/arcships/rutis/go/rutis/host"
)

func check(ok bool, err error) {
	if err != nil || !ok {
		panic(fmt.Sprint("host assertion: ", err))
	}
}

func cycle() {
	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
	defer cancel()
	h, err := host.Start(ctx, host.StartOptions{ConfigPath: "rutis.json"})
	check(h != nil, err)
	defer h.Close()
	check(h.WaitReady(ctx, host.WaitReadyOptions{}))
	events, err := h.Watch(ctx, host.WatchOptions{Loader: true})
	check(events != nil, err)
	count := 0
	err = h.RegisterServiceWithMethods("feedback", []string{"echo"}, func(method string, p []byte) ([]byte, error) {
		check(method == "echo", nil)
		count++
		return append([]byte("host:"), p...), nil
	})
	check(true, err)
	rows := func(n int) host.ReconcileOptions {
		return host.ReconcileOptions{Rows: []any{map[string]any{"id": "foreign", "name": "py:plugin", "config": map[string]any{"n": n}}}}
	}
	for _, n := range []int{41, 42, 13} {
		_, err = h.Reconcile(ctx, rows(n))
		if n == 13 {
			check(err != nil && strings.Contains(err.Error(), "candidate refused"), nil)
			n = 42
		} else {
			check(true, err)
			ev := <-events
			check(ev.Kind == "loader_changed", ev.Err)
		}
		res, err := h.Call(ctx, "foreign", "read")
		check(string(res) == fmt.Sprintf("%q", fmt.Sprintf("host:%d", n)), err)
	}
	_, err = h.Reconcile(ctx, host.ReconcileOptions{})
	check(count == 3, err)
	ev := <-events
	check(ev.Kind == "loader_changed", ev.Err)
	check(true, h.UnregisterService("feedback"))
	result, err := h.Shutdown(ctx, host.ShutdownOptions{DeadlineMS: 5000})
	check(result != nil && result.Clean, err)
	for extra := range events {
		panic(fmt.Sprint("leaked event ", extra))
	}
}
func main() {
	cycle()
	cycle()
	fmt.Println("ok", os.Getpid())
}
