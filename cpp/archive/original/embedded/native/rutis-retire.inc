// JSFinalizationRegistry flags use bit zero for scheduled_for_cleanup.
// Bits 1 and 2 describe work left on the normal, traced active list.
// Only the 26.15.0 layout pinned by this build uses this extension.
static constexpr int kRutisRestart = 2;
static constexpr int kRutisScanning = 4;

// Mark-compact can run ProcessJSWeakRefs on a background worker, so its
// opt-in test cannot depend on the embedding thread's TLS.
static std::atomic<Heap*> rutis_owners[128]{};
static bool RutisOwner(Heap* heap) {
  for (auto& p : rutis_owners)
    if (p.load(std::memory_order_acquire) == heap) return true;
  return false;
}

struct RutisCursor {
  Address* slot = nullptr;
  RutisCursor* next = nullptr;
  ~RutisCursor() {
    if (slot) GlobalHandles::Destroy(slot);
  }
};
static thread_local RutisCursor* rutis_cursors = nullptr;
static thread_local size_t rutis_dead_cells = 0;
static thread_local int64_t rutis_phase_us[4]{};
extern "C" __declspec(dllexport) void rutis_v8_timing_v4(int64_t* out) {
  for (int i=0; i<4; ++i) {
    out[i]=rutis_phase_us[i];
    rutis_phase_us[i]=0;
  }
}
static thread_local size_t rutis_confirmations = 0;

static void RutisOwnerScope(Heap* heap, bool enabled) {
  if (enabled) {
    for (auto& p : rutis_owners) {
      Heap* empty = nullptr;
      if (p.compare_exchange_strong(empty, heap) || empty == heap) return;
    }
    // Use stock weak processing when the opt-in set is full.
    return;
  }
  for (auto& p : rutis_owners) {
    Heap* current = heap;
    p.compare_exchange_strong(current, nullptr);
  }
  while (rutis_cursors) {
    auto* p = rutis_cursors;
    rutis_cursors = p->next;
    delete p;
  }
}

// The collector has already invalidated dead targets. Their cells remain
// on active_cells, preserving both holdings and unregister semantics. Move
// them with ordinary mutator barriers, only on the registered owner thread.
bool RutisRetireCells(Heap* heap, Tagged<JSFinalizationRegistry> fr) {
  int flags = fr->flags();
  if (!(flags & (kRutisRestart | kRutisScanning))) return false;
  DisallowGarbageCollection no_gc;
  Isolate* isolate = heap->isolate();
  auto current = fr->active_cells();
  for (auto** link = &rutis_cursors; *link;) {
    auto* p = *link;
    if (p->slot) {
      Tagged<WeakCell> cell = Cast<WeakCell>(Tagged<Object>(*p->slot));
      if (cell->finalization_registry() != fr) {
        link = &p->next;
        continue;
      }
      // A new death before the cursor or an unregister while suspended
      // invalidates the continuation. A detached cell has no predecessor.
      if (!(flags & kRutisRestart) &&
          (cell == fr->active_cells() || IsWeakCell(cell->prev())))
        current = cell;
    }
    *link = p->next;
    delete p;
  }
  int visited = 0, moved = 0;
  while (IsWeakCell(current)) {
    if (visited >= 1024 || moved >= 128) {
      // A weak global survives evacuation without keeping this registry
      // alive. The common all-dead prefix needs no cursor allocation.
      if (current != fr->active_cells()) {
        auto* cursor = new (std::nothrow) RutisCursor;
        if (!cursor) {
          // Allocation failure must not lose a suffix.
          visited = moved = 0;
          continue;
        }
        cursor->slot = isolate->global_handles()->Create(
            Tagged<Object>(current)).location();
        GlobalHandles::MakeWeak(&cursor->slot);
        cursor->next = rutis_cursors;
        rutis_cursors = cursor;
      }
      fr->set_flags((flags & ~kRutisRestart) | kRutisScanning);
      return true;
    }
    Tagged<WeakCell> cell = Cast<WeakCell>(current);
    current = cell->next();
    ++visited;
    if (!IsUndefined(cell->target(), isolate)) continue;
    cell->RemoveFromFinalizationRegistryCells(isolate);
    auto head = fr->cleared_cells();
    if (IsWeakCell(head)) Cast<WeakCell>(head)->set_prev(cell);
    cell->set_next(head);
    fr->set_cleared_cells(cell);
    ++rutis_dead_cells;
    ++moved;
  }
  fr->set_flags(flags & ~(kRutisRestart | kRutisScanning));
  return false;
}

extern "C" __declspec(dllexport) size_t rutis_v8_work_v4(int kind) {
  size_t& counter = kind ? rutis_confirmations : rutis_dead_cells;
  size_t result = counter;
  counter = 0;
  return result;
}
