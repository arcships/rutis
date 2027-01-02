package rutis

import (
	"context"
	"errors"
	"fmt"
	"io"
	"os"
	"reflect"
	goruntime "runtime"
	"sort"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/arcships/rutis/go/rutis/internal/convert"
	"github.com/arcships/rutis/go/rutis/internal/events"
	"github.com/arcships/rutis/go/rutis/internal/peer"
)

// features are what this runtime supports of the runtime contract.
// rows.announce: services rows provide without declaring them are announced
// to the host with their methods. plugin-values: a plugin
// definition this runtime handed over comes back to be described
// (`plugins.read`) and loaded as a row's entry
// (docs/design-plugin-values-2026-10-25.md §5).
var features = []string{"rows.v2", "hosts", "leaf", "scopes", "rows.announce", "plugin-values", "rows.default-scope"}

// RemoteError is an error thrown in another process.
type RemoteError = peer.RemoteError

// Ref marks v to cross by reference: the other process gets a proxy
// calling v's exported methods. Values otherwise cross as data.
func Ref(v any) any { return convert.Ref(v) }

// scopedID is how the service `name` is identified in the scope `label`:
// the name outside any scope, the name, a NUL and the label inside one.
func scopedID(name, label string, scoped bool) (string, error) {
	if strings.Contains(name, "\x00") || strings.Contains(label, "\x00") {
		return "", fmt.Errorf("service %q or its scope label contains NUL", name)
	}
	if !scoped {
		return name, nil
	}
	if label == "" {
		return "", fmt.Errorf("service %q has an empty scope label", name)
	}
	return name + "\x00" + label, nil
}

func handleOf(id string, generation int) string {
	if generation == 1 {
		return id
	}
	separator := "#"
	if strings.Contains(id, "\x00") {
		separator = "\x00"
	}
	return id + separator + strconv.Itoa(generation)
}

type providedService struct {
	row   string
	value any
	shape *Shape
	// This registration's identity: the withdrawal on the unload stack
	// deletes the entry only while it is still this one (a plugin may
	// provide the name again after calling the returned function). A `new`
	// each time: zero-sized values (`&struct{}{}`) may share an address.
	token *int
	// Its row is unloading: no other row sees it any more, its own row
	// still does until the withdrawal on its unload stack runs.
	unloading bool
}

type slot struct {
	row        string
	name       string
	methods    map[string]bool
	object     any
	present    bool
	handle     string
	generation int
	// Not declared: announced, with the methods of each object.
	announced bool
}

type handleEntry struct {
	id string
	// name is the service's name, as the plugin wrote it.
	name     string
	object   any
	shape    *Shape
	methods  map[string]bool
	current  bool
	released bool
	// gone: its row unloaded (see gone).
	gone bool
}

type row struct {
	key string
	// The row's id in the configuration (rows.load's `id`; the key when
	// not given): descriptors and reported lines call the row so.
	name string
	// A plugin's name in this binary, or a plugin definition this runtime
	// handed over (a *Definition back home).
	entry   any
	def     *Definition
	config  any
	exports map[string]map[string]string
	isolate map[string]string
	// The row's own `inject` (rows.load): names its plugin may use too.
	inject []string
	ctx    context.Context
	cancel context.CancelFunc
	// The unload stack: cleanups and the withdrawals of the services the row
	// provides, in the order they were registered, run in reverse when the
	// row unloads (as Rust's effects: a withdrawal is an effect too).
	steps    []func(context.Context) error
	provided []string
	tasks    sync.WaitGroup
	// The listener invocations running or queued: unload waits for them,
	// up to the shutdown deadline.
	listening sync.WaitGroup
	// Its scope chain, outermost first (rows.load).
	scope []Scope
	order int64
	// Ids of the slots of services it announced.
	announced []string
	// Announcements the host has yet to answer, while the row loads: each
	// waits for its answer, and an error is a refusal that fails the load.
	// Nil once it loaded.
	pending []func() error
	loading bool
	// Its unload stack is running: it registers no listener, cleanup or
	// service any more, while the emissions its cleanups make still reach
	// the other rows (§7.1). It leaves rt.rows when the stack ends.
	//
	// Not providedService.unloading, which says a service of this row is
	// already invisible to other rows (that starts with the same unload, but
	// the withdrawal on the stack runs later).
	unloading bool
}

// plugin is what descriptors call the row's plugin: its name, or, for a
// nameless plugin definition handed over as a value, the row's id.
func (r *row) plugin() string {
	if r.def.name != "" {
		return r.def.name
	}
	return r.name
}

func (r *row) id(name string) string {
	label, scoped := r.isolate[name]
	if !scoped {
		label, scoped = r.isolate[""]
	}
	id, err := scopedID(name, label, scoped)
	if err != nil {
		return name
	}
	return id
}

// runtimeState runs the rows one controller loads into this process.
type runtimeState struct {
	defs map[string]*Definition
	// The plugins not in defs, by name, as rows load them (the Tester's,
	// whose plugins are the tests').
	find    func(name string) *Definition
	session *peer.Peer

	mu       sync.Mutex
	rows     map[string]*row
	services map[string]providedService
	hosts    map[string]map[string]string
	slots    map[string]*slot
	handles  map[string]*handleEntry
	version  int64
	loaded   int64
	closing  bool
	// The listeners of each name, in position order, and by id.
	listeners   map[string][]*listener
	byID        map[string]*listener
	listenerSeq int64
	// The listeners this runtime withdrew and told the host about
	// (`events.off`), newest last, at most announcedRemembered: a dispatch
	// the host picked one for before the off reached it still calls it, and
	// the call answers as one that returns nothing (#1138).
	goneIDs   map[string]struct{}
	goneOrder []string
	// The lowest and highest positions given (Prepend takes one below).
	first, last int64
	// What the host calls this runtime (mount `runtime`), for descriptors.
	runtimeName string
	// The last generation each id's handles reached, kept as its slots go
	// and come again (a row restarting): a handle is never given to two
	// objects, so one held for a retired object stays retired.
	generations map[string]int

	// Frames for the host, queued under mu in the order they are taken and
	// sent by flush once mu is released: a write blocked by a far end that
	// does not read then never holds mu, which the session's reader needs.
	// outMu guards the queue; sendMu keeps the sends in queue order.
	outMu  sync.Mutex
	outbox []func()
	sendMu sync.Mutex
}

// post queues `send`, which writes to the session, behind every frame
// queued before; rt.mu is held. The caller flushes after releasing rt.mu.
func (rt *runtimeState) post(send func()) {
	rt.outMu.Lock()
	rt.outbox = append(rt.outbox, send)
	rt.outMu.Unlock()
}

// flush sends the queued frames in order; rt.mu is not held. Once it
// returns, every frame queued before the call is sent.
func (rt *runtimeState) flush() {
	rt.sendMu.Lock()
	defer rt.sendMu.Unlock()
	for {
		rt.outMu.Lock()
		if len(rt.outbox) == 0 {
			rt.outMu.Unlock()
			return
		}
		send := rt.outbox[0]
		rt.outbox[0] = nil
		rt.outbox = rt.outbox[1:]
		rt.outMu.Unlock()
		send()
	}
}

// relay closes `to` once `from` is closed.
func relay(from <-chan struct{}, to chan struct{}) {
	go func() {
		<-from
		close(to)
	}()
}

// Where a row's late failures are written (tests replace it).
var rowOutput io.Writer = os.Stderr

func newRuntime(defs []*Definition) *runtimeState {
	byName := map[string]*Definition{}
	for _, def := range defs {
		byName[def.key()] = def
	}
	return &runtimeState{
		defs:     byName,
		rows:     map[string]*row{},
		services: map[string]providedService{},
		hosts:    map[string]map[string]string{},
		slots:    map[string]*slot{},
		handles:  map[string]*handleEntry{},

		listeners: map[string][]*listener{},
		byID:      map[string]*listener{},

		generations: map[string]int{},
	}
}

func (rt *runtimeState) names() string {
	names := make([]string, 0, len(rt.defs))
	for name := range rt.defs {
		names = append(names, name)
	}
	sort.Strings(names)
	return strings.Join(names, ", ")
}

func (rt *runtimeState) definition(entry string) (*Definition, error) {
	def := rt.defs[entry]
	if def == nil && rt.find != nil {
		def = rt.find(entry)
	}
	if def == nil {
		return nil, &peer.RemoteError{Name: "NotFound", Message: fmt.Sprintf("plugin %s is not in this binary; it has: %s", entry, rt.names())}
	}
	if def.api > PluginAPI {
		return nil, fmt.Errorf("plugin %s needs plugin API %d; this runtime supports %d", entry, def.api, PluginAPI)
	}
	return def, nil
}

// entryDefinition is the plugin of a row's entry: a plugin's name in this
// binary, or a plugin definition this runtime handed over, back home as
// itself (docs/design-plugin-values-2026-10-25.md §5).
func (rt *runtimeState) entryDefinition(entry any) (*Definition, error) {
	switch e := entry.(type) {
	case string:
		return rt.definition(e)
	case *Definition:
		if e == nil {
			break
		}
		if e.remote != nil {
			return nil, errors.New("a plugin definition of another process cannot be loaded here: hand it back to the runtime that defined it")
		}
		if e.api > PluginAPI {
			return nil, fmt.Errorf("%s needs plugin API %d; this runtime supports %d", called(e.name), e.api, PluginAPI)
		}
		return e, nil
	}
	return nil, errors.New("not a plugin definition: expected a rutis.Define result")
}

// ── Services ─────────────────────────────────────────────────────

func same(a, b any) bool {
	if a == nil || b == nil {
		return a == nil && b == nil
	}
	ta, tb := reflect.TypeOf(a), reflect.TypeOf(b)
	if ta != tb || !ta.Comparable() {
		return false
	}
	return a == b
}

// refresh reports the object now in an exported slot under a new handle;
// rt.mu is held, and the report is queued (post).
func (rt *runtimeState) refresh(id string) {
	s := rt.slots[id]
	if s == nil {
		return
	}
	var current any
	present := false
	if provided, ok := rt.services[id]; ok && provided.row == s.row && !provided.unloading {
		current, present = provided.value, true
	}
	if present == s.present && same(current, s.object) {
		return
	}
	if s.handle != "" {
		rt.retire(s.handle)
	}
	s.object, s.present, s.handle = current, present, ""
	if present {
		rt.generations[id]++
		s.generation = rt.generations[id]
		s.handle = handleOf(id, s.generation)
		var shape *Shape
		if r := rt.rows[s.row]; r != nil {
			shape = r.def.provides[s.name]
		}
		if s.announced {
			s.methods = map[string]bool{}
			for wire := range convert.Methods(reflect.TypeOf(current)) {
				s.methods[wire] = true
			}
		}
		rt.handles[s.handle] = &handleEntry{id: id, name: s.name, object: current, shape: shape, methods: s.methods, current: true}
	}
	rt.version++
	if rt.session != nil && !rt.closing {
		session := rt.session
		var handle any
		if s.handle != "" {
			handle = s.handle
		}
		if !s.announced {
			args := []any{id, handle, rt.version}
			rt.post(func() { session.Notify("", "service", args) })
			return
		}
		// An announced service says whose it is and what it offers, and a
		// row loading answers once rutis has heard it (a refusal fails the
		// row there).
		methods := map[string]any{}
		for wire := range s.methods {
			methods[wire] = "async"
		}
		args := []any{id, handle, rt.version, map[string]any{"row": s.row, "methods": methods}}
		answered := make(chan struct{})
		rt.post(func() { relay(session.Announce("", "service", args), answered) })
		if r := rt.rows[s.row]; r != nil && r.loading {
			r.pending = append(r.pending, func() error { <-answered; return nil })
		}
	}
}

func (rt *runtimeState) retire(handle string) {
	entry := rt.handles[handle]
	if entry == nil {
		return
	}
	entry.current = false
	if entry.released {
		delete(rt.handles, handle)
	}
}

// gone marks every handle on the objects of slot id, the current one and
// those it replaced, as gone: its row unloaded, and a caller still holding
// one (an optional service, leased at start) is told the service is not
// available. The released ones are forgotten. A handle its row replaced
// while running keeps its object until then, as a snapshot of a service
// does in Rust. mu is held.
func (rt *runtimeState) gone(id string) {
	for handle, entry := range rt.handles {
		if entry.id != id {
			continue
		}
		entry.current = false
		entry.gone = true
		if entry.released {
			delete(rt.handles, handle)
		}
	}
}

func (rt *runtimeState) provide(r *row, name string, value any) func() {
	id := r.id(name)
	shape := r.def.provides[name]
	if value == nil {
		panic(fmt.Sprintf("rutis: provide %s: a nil service", name))
	}
	// Not declared: its methods are its exported ones, all async.
	if shape != nil && !reflect.TypeOf(value).AssignableTo(shape.typ) {
		panic(fmt.Sprintf("rutis: provide %s: %T is not the %s Provides declares", name, value, shape.typ))
	}
	rt.mu.Lock()
	// A task of an unloaded row providing: refused, or the service would
	// outlive its row and the row's next load find it taken. Reported, not
	// a panic: a plain goroutine or timer calling it recovers nothing.
	if rt.rows[r.key] != r || r.unloading {
		rt.mu.Unlock()
		fmt.Fprintf(rowOutput, "rutis: row %s is not active: service %s is not provided\n", r.name, name)
		return func() {}
	}
	if existing, ok := rt.services[id]; ok {
		owner := rt.rowName(existing.row)
		rt.mu.Unlock()
		// The sentence every provider gives (#937): who holds it, and what
		// to do.
		panic(fmt.Sprintf("%s is already provided by %s: rename one of them", name, owner))
	}
	rt.services[id] = providedService{row: r.key, value: value, shape: shape, token: new(int)}
	r.provided = append(r.provided, id)
	// Not declared: announced, with its exported methods.
	if rt.slots[id] == nil && !strings.Contains(name, "#") {
		rt.slots[id] = &slot{row: r.key, name: name, announced: true}
		r.announced = append(r.announced, id)
	}
	rt.refresh(id)
	token := rt.services[id].token
	// The withdrawal is an entry of the unload stack, as an effect is: a
	// cleanup registered after this one runs before it and still reads the
	// service; one registered before runs after it and does not.
	r.steps = append(r.steps, func(context.Context) error {
		rt.withdrawService(r, id, token)
		return nil
	})
	rt.mu.Unlock()
	rt.flush()
	return func() {
		rt.withdrawService(r, id, token)
	}
}

// withdrawService removes the service registration `token` put in `id`, and the
// name from the row's `provided`: called by the returned function, or by
// the registration's own entry on the unload stack. Whichever comes first
// does it; the other finds it gone.
func (rt *runtimeState) withdrawService(r *row, id string, token *int) {
	rt.mu.Lock()
	if existing, ok := rt.services[id]; ok && existing.row == r.key && existing.token == token {
		delete(rt.services, id)
		for i, provided := range r.provided {
			if provided == id {
				r.provided = append(r.provided[:i], r.provided[i+1:]...)
				break
			}
		}
		rt.refresh(id)
	}
	rt.mu.Unlock()
	rt.flush()
}

// rowName is the name of the row `key` (rt.mu held), as the configuration
// calls it; the key when it is gone.
func (rt *runtimeState) rowName(key string) string {
	if r := rt.rows[key]; r != nil && r.name != "" {
		return r.name
	}
	return key
}

func printable(id string) string { return strings.ReplaceAll(id, "\x00", "@") }

// ── Rows ─────────────────────────────────────────────────────────

func (rt *runtimeState) load(ctx context.Context, key, entry string, config any, exports map[string]map[string]string, isolate map[string]string, scope []Scope) error {
	return rt.loadNamed(ctx, key, key, entry, config, exports, isolate, nil, scope)
}

// loadNamed loads row key, whose id in the configuration is name.
// entry is a plugin's name in this binary, or a plugin definition this
// runtime handed over.
func (rt *runtimeState) loadNamed(ctx context.Context, key, name string, entry any, config any, exports map[string]map[string]string, isolate map[string]string, inject []string, scope []Scope) error {
	def, err := rt.entryDefinition(entry)
	if err != nil {
		return err
	}
	if name == "" {
		name = key
	}
	r := &row{key: key, name: name, entry: entry, def: def, config: config, exports: exports, isolate: isolate, inject: inject, scope: scope, loading: true}
	rt.mu.Lock()
	if _, loaded := rt.rows[key]; loaded {
		rt.mu.Unlock()
		return fmt.Errorf("row %s is already loaded", key)
	}
	for name, label := range isolate {
		if _, err := scopedID(name, label, true); err != nil {
			rt.mu.Unlock()
			return err
		}
	}
	for name := range exports {
		if strings.Contains(name, "#") {
			rt.mu.Unlock()
			return fmt.Errorf("service name %s cannot be projected", name)
		}
		if existing := rt.slots[r.id(name)]; existing != nil {
			owner := rt.rowName(existing.row)
			rt.mu.Unlock()
			return fmt.Errorf("%s is already provided by %s: rename one of them", name, owner)
		}
	}
	// The row's context outlives the rows.load call, keeping its chain.
	r.ctx, r.cancel = context.WithCancel(context.WithoutCancel(ctx))
	rt.loaded++
	r.order = rt.loaded
	rt.rows[key] = r
	for name, methods := range exports {
		allowed := map[string]bool{}
		for method := range methods {
			allowed[method] = true
		}
		rt.slots[r.id(name)] = &slot{row: key, name: name, methods: allowed}
	}
	rt.mu.Unlock()
	_, err = peer.Protect(func() (any, error) {
		return nil, def.apply(&Ctx{Context: r.ctx, rt: rt, row: r}, config)
	})
	if err != nil {
		if unloadErr := rt.unload(ctx, key); unloadErr != nil {
			return errors.Join(err, unloadErr)
		}
		return err
	}
	rt.mu.Lock()
	for name := range exports {
		rt.refresh(r.id(name))
	}
	pending := r.pending
	r.pending, r.loading = nil, false
	rt.mu.Unlock()
	rt.flush()
	// rutis has published the announced services (or refused one, which
	// fails the row there) and registered the row's listeners before it
	// hears that the row loaded. A refused listener fails the load (§4.4).
	var refused error
	for _, wait := range pending {
		if err := wait(); err != nil && refused == nil {
			refused = err
		}
	}
	if refused != nil {
		if unloadErr := rt.unload(ctx, key); unloadErr != nil {
			return errors.Join(refused, unloadErr)
		}
		return refused
	}
	return nil
}

func (rt *runtimeState) unload(ctx context.Context, key string) error {
	rt.mu.Lock()
	r := rt.rows[key]
	if r == nil || r.unloading {
		rt.mu.Unlock()
		return nil
	}
	// Its listeners are off the table at once (`forgetListeners`). The row
	// itself stays loaded until its unload stack ends, so the emissions its
	// cleanups make still reach the other rows (§7.1).
	r.unloading = true
	rt.forgetListeners(r)
	// From here on no other row sees what this one provides; it still does,
	// until each withdrawal's place on the unload stack comes (as Rust's
	// read_binding_as: `provider.state() != Active` hides it from others,
	// its own subtree reads it until the record is drained). The host hears
	// the withdrawals now, before the row is gone from it.
	for _, id := range append([]string{}, r.provided...) {
		if existing, ok := rt.services[id]; ok && existing.row == key {
			existing.unloading = true
			rt.services[id] = existing
			rt.refresh(id)
		}
	}
	ids := append([]string{}, r.announced...)
	for name := range r.exports {
		ids = append(ids, r.id(name))
	}
	for _, id := range ids {
		if s := rt.slots[id]; s != nil && s.row == key {
			delete(rt.slots, id)
			rt.gone(id)
		}
	}
	r.announced = nil
	steps := r.steps
	r.steps = nil
	rt.mu.Unlock()
	rt.flush()
	r.cancel()
	waitListeners(r)
	r.tasks.Wait()
	var errs []error
	for i := len(steps) - 1; i >= 0; i-- {
		step := steps[i]
		if _, err := peer.Protect(func() (any, error) { return nil, step(ctx) }); err != nil {
			errs = append(errs, err)
		}
	}
	rt.mu.Lock()
	r.provided = nil
	// Its cleanups may emit, or register listeners: both stop here (§7.1).
	delete(rt.rows, key)
	rt.mu.Unlock()
	return errors.Join(errs...)
}

func (rt *runtimeState) update(ctx context.Context, key string, config any) error {
	rt.mu.Lock()
	r := rt.rows[key]
	if r == nil || r.unloading {
		rt.mu.Unlock()
		return fmt.Errorf("row %s is not loaded", key)
	}
	// The host keeps the row (`rows.update`), so its table still has the old
	// listeners until the unload's `events.off`: a call it picked for one
	// answers nothing (#1138).
	ids := make([]string, 0, len(rt.byID))
	for id, l := range rt.byID {
		if l.row == r {
			ids = append(ids, id)
		}
	}
	rt.announcedGone(ids)
	rt.mu.Unlock()
	// Leaf plugins have no volatile fields: a new config restarts the row.
	if err := rt.unload(ctx, key); err != nil {
		return err
	}
	return rt.loadNamed(ctx, key, r.name, r.entry, config, r.exports, r.isolate, r.inject, r.scope)
}

// waitListeners waits for the row's running listeners, cancelled, at most
// the shutdown deadline; then it gives them up (§7.1).
func waitListeners(r *row) {
	done := make(chan struct{})
	go func() { r.listening.Wait(); close(done) }()
	budget := endedBudget()
	timer := time.NewTimer(budget)
	defer timer.Stop()
	select {
	case <-done:
	case <-timer.C:
		events.Report(fmt.Sprintf("rutis: listeners of row %s still running after %ss; unloading anyway", r.name, strconv.FormatFloat(budget.Seconds(), 'f', -1, 64)))
	}
}

// dispose unloads every row, latest first. It returns ctx's error when it
// gave up cleanups that had not finished by then.
func (rt *runtimeState) dispose(ctx context.Context) error {
	rt.mu.Lock()
	rows := make([]*row, 0, len(rt.rows))
	for _, r := range rt.rows {
		rows = append(rows, r)
	}
	rt.mu.Unlock()
	sort.Slice(rows, func(i, j int) bool { return rows[i].order < rows[j].order })
	for i := len(rows) - 1; i >= 0; i-- {
		done := make(chan struct{})
		go func(key string) {
			defer close(done)
			_ = rt.unload(ctx, key)
		}(rows[i].key)
		select {
		case <-done:
		case <-ctx.Done():
			fmt.Fprintf(os.Stderr, "rutis: gave up the cleanups of row %s and those after it: %v\n", rows[i].name, ctx.Err())
			return ctx.Err()
		}
	}
	return nil
}

// ── Dispatch ─────────────────────────────────────────────────────

func (rt *runtimeState) dispatch(ctx context.Context, target, method string, args []any) (any, error) {
	rt.mu.Lock()
	closing := rt.closing
	rt.mu.Unlock()
	if closing {
		return nil, errors.New("runtime is closing")
	}
	if target == "" {
		return rt.control(ctx, method, args)
	}
	rt.mu.Lock()
	entry := rt.handles[target]
	gone := entry != nil && entry.gone
	rt.mu.Unlock()
	if entry == nil {
		return nil, fmt.Errorf("unknown or released service object %s", printable(target))
	}
	// Its row unloaded: a caller still holding it (an optional service,
	// leased at start) is told it is gone.
	if gone {
		return nil, unavailable(entry.name)
	}
	object := reflect.ValueOf(entry.object)
	callee := convert.Callee{Service: entry.name, Method: method}
	index, ok := entry.shape.index(object, method)
	if !ok || (entry.methods != nil && !entry.methods[method]) {
		var names []string
		if entry.methods != nil {
			for name := range entry.methods {
				names = append(names, name)
			}
		} else {
			for name := range entry.shape.wires(object) {
				names = append(names, name)
			}
		}
		return nil, convert.NoMethod(callee, names)
	}
	return convert.CallMethod(ctx, object, index, args, callee)
}

func argument[T any](args []any, i int) (T, error) {
	var out T
	if i >= len(args) {
		return out, nil
	}
	err := convert.Decode(args[i], &out)
	return out, err
}

func (rt *runtimeState) control(ctx context.Context, method string, args []any) (any, error) {
	switch method {
	case "mount":
		mount, err := argument[struct {
			// The name the host gives this runtime, which descriptors of
			// its listeners carry; optional.
			Runtime string
		}](args, 0)
		if err != nil {
			return nil, fmt.Errorf("mount: %w", err)
		}
		rt.mu.Lock()
		rt.runtimeName = mount.Runtime
		rt.mu.Unlock()
		return map[string]any{
			"services":       map[string]any{},
			"features":       features,
			"implementation": map[string]string{"name": Implementation, "version": Version},
			"engine":         map[string]string{"name": "go", "version": goruntime.Version()},
		}, nil
	case "events.call":
		// Served by arrive on the reading goroutine; here only when called
		// directly.
		return rt.arrive(ctx, method, args)()
	case "dispose":
		rt.mu.Lock()
		rt.closing = true
		rt.mu.Unlock()
		rt.dispose(ctx)
		if rt.session != nil {
			rt.session.Drain(ctx)
		}
		return nil, nil
	case "rows.load":
		key, err := argument[string](args, 0)
		if err != nil {
			return nil, err
		}
		// A plugin's name in this binary, or a plugin definition this
		// runtime handed over.
		var entry any
		if len(args) > 1 {
			if def, ok := args[1].(*Definition); ok {
				entry = def
			}
		}
		if entry == nil {
			name, err := argument[string](args, 1)
			if err != nil {
				return nil, err
			}
			entry = name
		}
		var config any = peer.Undefined
		if len(args) > 2 {
			config = args[2]
		}
		pairs, err := argument[[][2]string](args, 3)
		if err != nil {
			return nil, fmt.Errorf("isolate: %w", err)
		}
		isolate := map[string]string{}
		for _, pair := range pairs {
			isolate[pair[0]] = pair[1]
		}
		exports, err := argument[map[string]map[string]string](args, 5)
		if err != nil {
			return nil, fmt.Errorf("exports: %w", err)
		}
		// args[4], the row's own `inject`: services its plugin may use too,
		// as in the Python runtime. A Cordis row waits for them in Cordis;
		// rutis gates a leaf row on its plugin's own list.
		var inject []string
		if len(args) > 4 && args[4] != nil {
			if inject, err = argument[[]string](args, 4); err != nil {
				return nil, fmt.Errorf("inject: %w", err)
			}
		}
		// The seventh, from rutis 0.13: the row's scope chain and its id.
		placed, err := argument[struct {
			Scope []Scope
			ID    string `json:"id"`
		}](args, 6)
		if err != nil {
			return nil, fmt.Errorf("scope: %w", err)
		}
		return nil, rt.loadNamed(ctx, key, placed.ID, entry, config, exports, isolate, inject, placed.Scope)
	case "rows.update":
		key, err := argument[string](args, 0)
		if err != nil {
			return nil, err
		}
		var config any = peer.Undefined
		if len(args) > 1 {
			config = args[1]
		}
		return nil, rt.update(ctx, key, config)
	case "rows.unload":
		key, err := argument[string](args, 0)
		if err != nil {
			return nil, err
		}
		return nil, rt.unload(ctx, key)
	case "rows.schema":
		entry, err := argument[string](args, 0)
		if err != nil {
			return nil, err
		}
		def, err := rt.definition(entry)
		if err != nil {
			return nil, err
		}
		return def.describe(), nil
	case "plugins.read":
		// A plugin definition this runtime handed over, back home: what it
		// declares, with its name.
		var value any
		if len(args) > 0 {
			value = args[0]
		}
		def, ok := value.(*Definition)
		if !ok || def == nil {
			return nil, errors.New("not a plugin definition: expected a rutis.Define result")
		}
		if _, err := rt.entryDefinition(def); err != nil {
			return nil, err
		}
		described := def.describe()
		described["name"] = nil
		if def.name != "" {
			described["name"] = def.name
		}
		// A value has no package version of its own.
		described["version"] = nil
		return described, nil
	case "hosts.provide":
		name, err := argument[string](args, 0)
		if err != nil {
			return nil, err
		}
		methods, err := argument[map[string]string](args, 1)
		if err != nil {
			return nil, err
		}
		label, err := argument[*string](args, 2)
		if err != nil {
			return nil, err
		}
		id, err := scopedID(name, deref(label), label != nil)
		if err != nil {
			return nil, err
		}
		rt.mu.Lock()
		defer rt.mu.Unlock()
		if _, exists := rt.hosts[id]; exists {
			return nil, fmt.Errorf("host service %s is already provided", printable(id))
		}
		if methods == nil {
			methods = map[string]string{}
		}
		rt.hosts[id] = methods
		return nil, nil
	case "hosts.withdraw":
		id, err := argument[string](args, 0)
		if err != nil {
			return nil, err
		}
		rt.mu.Lock()
		delete(rt.hosts, id)
		rt.mu.Unlock()
		return nil, nil
	case "release":
		handle, err := argument[string](args, 0)
		if err != nil {
			return nil, err
		}
		rt.mu.Lock()
		if entry := rt.handles[handle]; entry != nil {
			entry.released = true
			if !entry.current {
				delete(rt.handles, handle)
			}
		}
		rt.mu.Unlock()
		return nil, nil
	case "get":
		handle, err := argument[string](args, 0)
		if err != nil {
			return nil, err
		}
		property, err := argument[string](args, 1)
		if err != nil {
			return nil, err
		}
		rt.mu.Lock()
		entry := rt.handles[handle]
		gone := entry != nil && entry.gone
		rt.mu.Unlock()
		if entry == nil {
			return nil, fmt.Errorf("unknown or released service object %s", printable(handle))
		}
		if gone {
			return nil, unavailable(entry.name)
		}
		return convert.Property(reflect.ValueOf(entry.object), property)
	}
	return nil, fmt.Errorf("unknown control method %s", method)
}

func deref(s *string) string {
	if s == nil {
		return ""
	}
	return *s
}

// ── Ctx ──────────────────────────────────────────────────────────

// Ctx is what Apply receives. It is a context.Context cancelled when the
// plugin unloads: goroutines the plugin starts should watch it.
type Ctx struct {
	context.Context
	rt  *runtimeState
	row *row
}

// Use binds the service `name`, which the plugin or its row injects (in
// Inject, in its row's `inject`, or by providing it now), to `target`: a
// pointer to a struct of function fields, or to a *Service. When the
// provider is in this process, also a pointer to an interface its object
// implements, to that object's type, or to `any`: the object itself. An
// `any` target for a provider in another process takes its *Service; a
// non-empty interface it cannot fill. A required service that went is an
// error; an Optional one is read with Get (as Rust's `require` reads only
// the injects).
//
// A field calls the service method its name maps to (Ask -> ask; a
// `rutis:"name"` tag overrides). The struct may list only the methods it
// uses, but each field must match a method the service declares. A field
// is a func with an optional leading context.Context and an error as its
// last result, after at most one value; a field whose type is exactly the
// method a provider in this process declares takes that method as it is,
// with no error needed last.
func (c *Ctx) Use(name string, target any) error {
	if !c.uses(name) {
		return peer.NewCoded("BindingError", "not-declared", map[string]any{"service": name}, "service %s is not available to this plugin, which does not declare it in Inject: add %q to its Inject", name, name)
	}
	service := c.service(name)
	if service == nil {
		return unavailable(name)
	}
	return service.bind(target)
}

// Get binds the optional service `name`, in Optional or declared as for
// Use, to `target` as Use does, and reports whether it is there: false,
// with `target` untouched, when it is not. A host service is leased in if
// rutis had it when the plugin started: one that comes later is sure to be
// seen only once the plugin restarts (until then, one this process already
// has is read too), and one whose provider went says it is not available
// when called.
func (c *Ctx) Get(name string, target any) (bool, error) {
	// Not declared, it is never leased in: say what to declare rather
	// than report it absent forever.
	if !c.declares(name) {
		return false, peer.NewCoded("BindingError", "not-declared", map[string]any{"service": name}, "service %s is not available to this plugin, which does not declare it: add %q to its Optional (or to its Inject, if it cannot run without it)", name, name)
	}
	service := c.service(name)
	if service == nil {
		return false, nil
	}
	return true, service.bind(target)
}

// uses says whether the plugin may Use `name`: it or its row injects it
// (Inject, its row's `inject`), or it provides it now (a plugin reads what
// it provides). Not Optional, as Rust's `require`.
func (c *Ctx) uses(name string) bool {
	if contains(c.row.def.inject, name) || contains(c.row.inject, name) {
		return true
	}
	// What the row provides changes as it provides, withdraws and unloads,
	// under the runtime's lock.
	id := c.row.id(name)
	c.rt.mu.Lock()
	defer c.rt.mu.Unlock()
	return contains(c.row.provided, id)
}

// declares says whether the plugin may Get `name`: what it may Use, and
// Optional.
func (c *Ctx) declares(name string) bool {
	return contains(c.row.def.optional, name) || c.uses(name)
}

// service is the service `name` as the row sees it now: one a row in this
// process provides, else one the host leased in; nil when neither.
func (c *Ctx) service(name string) *Service {
	id := c.row.id(name)
	c.rt.mu.Lock()
	local, isLocal := c.rt.services[id]
	// One its row provides and is unloading is its own row's still, and no
	// other row's: as Rust's read_binding_as, where a provider out of
	// Active hides what it provides from every reader but its own subtree.
	if isLocal && local.unloading && local.row != c.row.key {
		isLocal = false
	}
	methods, isHost := c.rt.hosts[id]
	c.rt.mu.Unlock()
	switch {
	case isLocal:
		return localService(name, local, c.rt.rowName(local.row))
	case isHost:
		return c.rt.hostService(name, id, methods)
	}
	return nil
}

// unavailable is the error for a declared service that is not there (now).
func unavailable(name string) error {
	return peer.NewCoded("BindingError", "unavailable", map[string]any{"service": name}, "service %s is not available", name)
}

// Provide provides `value` as the service `name` until the plugin unloads,
// or until the returned function is called. Provides must declare `name`,
// and `value` must be of the type declared there; otherwise Provide panics
// (in Apply, the load fails).
func (c *Ctx) Provide(name string, value any) func() {
	return c.rt.provide(c.row, name, value)
}

// Effect registers a cleanup, run when the plugin unloads (latest first).
func (c *Ctx) Effect(cleanup func(context.Context) error) {
	c.rt.mu.Lock()
	active := c.rt.rows[c.row.key] == c.row && !c.row.unloading
	if active {
		c.row.steps = append(c.row.steps, cleanup)
	}
	name := c.row.name
	c.rt.mu.Unlock()
	if !active {
		// As Rust's InactiveEffect: the stack it would join is the one the
		// unload took, so it would never run.
		fmt.Fprintf(rowOutput, "rutis: row %s is not active: cleanup is not registered\n", name)
	}
}

// Go runs `task` on a goroutine of its own: a panic is recovered and
// written to stderr; when the plugin unloads, the context is cancelled and
// the unload waits for `task` to return.
func (c *Ctx) Go(task func(context.Context) error) {
	c.row.tasks.Add(1)
	go func() {
		defer c.row.tasks.Done()
		if _, err := peer.Protect(func() (any, error) { return nil, task(c.Context) }); err != nil && !errors.Is(err, context.Canceled) {
			fmt.Fprintf(os.Stderr, "rutis: a task of row %s failed: %v\n", c.row.name, err)
		}
	}()
}

func sortedKeys[V any](m map[string]V) []string {
	keys := make([]string, 0, len(m))
	for key := range m {
		keys = append(keys, key)
	}
	sort.Strings(keys)
	return keys
}

func contains(list []string, item string) bool {
	for _, x := range list {
		if x == item {
			return true
		}
	}
	return false
}

// ── Services ─────────────────────────────────────────────────────

// Service is a service used by name, or an object with methods of another
// process received as `any` (#687 §四): its methods call the original
// object; it has no method table.
type Service struct {
	name    string
	methods map[string]string
	local   *providedService
	// row: the name of the row providing it in this process, "" when this
	// process does not provide it: a method it lacks says whose the name is
	// (#937).
	row  string
	call func(ctx context.Context, method string, args []any) (any, error)
	// object: the far end's object this is, if it is one.
	object *peer.RemoteObject
}

// Methods maps the service's methods to "sync" or "async"; nil for an
// object of another process, whose methods are known only to it.
func (s *Service) Methods() map[string]string { return s.methods }

// Local reports whether a plugin in this process provides the service:
// then calls reach the provider's object directly, without the session.
func (s *Service) Local() bool { return s.local != nil }

// Call calls `method` with `args` and decodes its result into `result` (a
// pointer, or nil).
func (s *Service) Call(ctx context.Context, method string, result any, args ...any) error {
	if ctx == nil {
		panic("rutis: a nil context: pass the context.Context your caller gave you")
	}
	// An object has no method table: one it lacks is its process's to say.
	if _, ok := s.methods[method]; !ok && s.object == nil {
		return convert.NoMethodOf(
			convert.Callee{Service: s.name, Method: method},
			sortedKeys(s.methods),
			s.row,
		)
	}
	converted, err := convert.ToPeerArgs(args)
	if err != nil {
		return err
	}
	value, err := s.call(ctx, method, converted)
	if err != nil {
		return err
	}
	if value, err = peer.Settle(ctx, value); err != nil {
		return err
	}
	return convert.Decode(value, result)
}

// lacking says why `object` does not implement the interface `want`, in the
// words the Go compiler uses for it: the first method it has not, or the
// first whose type differs.
func lacking(object reflect.Value, want reflect.Type) string {
	for i := 0; i < want.NumMethod(); i++ {
		method := want.Method(i)
		have, ok := object.Type().MethodByName(method.Name)
		if !ok {
			// Provided as a value, its pointer has the method: the
			// compiler says so rather than calling it missing.
			if object.Kind() != reflect.Pointer {
				if _, onPointer := reflect.PointerTo(object.Type()).MethodByName(method.Name); onPointer {
					return "method " + method.Name + " has pointer receiver"
				}
			}
			return "missing method " + method.Name
		}
		// A concrete method's type starts with its receiver, an interface
		// method's does not.
		in := make([]reflect.Type, 0, have.Type.NumIn()-1)
		for j := 1; j < have.Type.NumIn(); j++ {
			in = append(in, have.Type.In(j))
		}
		out := make([]reflect.Type, 0, have.Type.NumOut())
		for j := 0; j < have.Type.NumOut(); j++ {
			out = append(out, have.Type.Out(j))
		}
		if reflect.FuncOf(in, out, have.Type.IsVariadic()) != method.Type {
			return "wrong type for method " + method.Name
		}
	}
	return "missing method"
}

func localService(name string, local providedService, row string) *Service {
	value := reflect.ValueOf(local.value)
	methods := map[string]string{}
	for wire := range local.shape.wires(value) {
		// Not declared: async, as rutis sees it.
		kind := "async"
		if local.shape != nil {
			kind = local.shape.methods[wire].kind
		}
		methods[wire] = kind
	}
	return &Service{
		name:    name,
		methods: methods,
		local:   &local,
		row:     row,
		call: func(ctx context.Context, method string, args []any) (any, error) {
			fn, ok := local.shape.method(value, method)
			callee := convert.Callee{Service: name, Method: method}
			if !ok {
				return nil, convert.NoMethodOf(callee, sortedKeys(methods), row)
			}
			return convert.CallAs(ctx, fn, args, callee)
		},
	}
}

func (rt *runtimeState) hostService(name, id string, methods map[string]string) *Service {
	return &Service{
		name:    name,
		methods: methods,
		call: func(ctx context.Context, method string, args []any) (any, error) {
			session := rt.session
			if session == nil {
				return nil, peer.HostGone(nil)
			}
			value, err := session.Call(ctx, "host:"+id, method, args, methods[method] == "sync")
			if err != nil {
				return nil, err
			}
			return peer.Settle(ctx, value)
		},
	}
}

var serviceType = reflect.TypeFor[Service]()

// objectService is an object of another process as a *Service: its calls
// are asynchronous calls of the object's methods.
func objectService(object *peer.RemoteObject) *Service {
	return &Service{
		object: object,
		call: func(ctx context.Context, method string, args []any) (any, error) {
			return object.Call(ctx, method, args, false)
		},
	}
}

// An object of another process received as `any` or *Service is a
// *Service; handed on, it is that object again (#687 §四).
func init() {
	convert.ServiceType = reflect.TypeFor[*Service]()
	convert.ObjectFromPeer = func(object *peer.RemoteObject) any {
		return object.As(func() any { return objectService(object) })
	}
	convert.ServiceToPeer = func(value any) (*peer.RemoteObject, bool) {
		service := value.(*Service)
		return service.object, service.object != nil
	}
}

// bind fills `target`: a *Service, or a pointer to a struct of function
// fields.
func (s *Service) bind(target any) error {
	pointer := reflect.ValueOf(target)
	if pointer.Kind() != reflect.Pointer || pointer.IsNil() {
		return fmt.Errorf("use %s: the target must be a non-nil pointer", s.name)
	}
	value := pointer.Elem()
	if value.Type() == serviceType {
		value.Set(reflect.ValueOf(*s))
		return nil
	}
	if value.Type() == reflect.TypeFor[*Service]() {
		value.Set(reflect.ValueOf(s))
		return nil
	}
	// In this process, the provider's object itself when the target can
	// hold it (an interface it implements, its own type, any): as every
	// other language gives it, and as Rust's `require` gives its Arc.
	if s.local != nil {
		object := reflect.ValueOf(s.local.value)
		if object.Type().AssignableTo(value.Type()) {
			value.Set(object)
			return nil
		}
	}
	if value.Kind() == reflect.Interface {
		// any: what is not in this process is this proxy, as an object of
		// another process received as any is.
		if value.NumMethod() == 0 {
			value.Set(reflect.ValueOf(s))
			return nil
		}
		if s.local != nil {
			return fmt.Errorf("use %s: %s does not implement %s (%s)", s.name, reflect.TypeOf(s.local.value), value.Type(), lacking(reflect.ValueOf(s.local.value), value.Type()))
		}
		// A service of another process has methods, not a Go type: nothing
		// can implement the interface for it.
		return fmt.Errorf("use %s: %s is an interface, which only a service provided in this process fills: for one of another process, use a struct of function fields or *advanced.Service", s.name, value.Type())
	}
	if value.Kind() != reflect.Struct {
		return fmt.Errorf("use %s: the target must point to a struct of function fields or a *advanced.Service, not %s", s.name, value.Type())
	}
	for _, field := range reflect.VisibleFields(value.Type()) {
		if !field.IsExported() || field.Anonymous {
			continue
		}
		if field.Type.Kind() != reflect.Func {
			return fmt.Errorf("use %s: field %s is not a function", s.name, field.Name)
		}
		wire := convert.WireName(field.Name)
		if tag, ok := field.Tag.Lookup("rutis"); ok && tag != "" {
			wire = tag
		}
		// The provider's own method, in this process: called as it is, so
		// the rules for crossing (an error last, arguments that encode) do
		// not apply to it.
		if s.local != nil {
			if fn, ok := s.local.shape.method(reflect.ValueOf(s.local.value), wire); ok && fn.Type() == field.Type {
				value.FieldByIndex(field.Index).Set(fn)
				continue
			}
		}
		if _, declared := s.methods[wire]; !declared {
			return fmt.Errorf("use %s: field %s calls %s, which the service does not declare", s.name, field.Name, wire)
		}
		if err := convert.CheckSignature(field.Type, true); err != nil {
			return fmt.Errorf("use %s: field %s: %w", s.name, field.Name, err)
		}
		method := wire
		value.FieldByIndex(field.Index).Set(convert.MakeFunc(field.Type, func(ctx context.Context, args []any) (any, error) {
			return s.call(ctx, method, args)
		}))
	}
	return nil
}
