  // Freeze only the current wave. Newly discovered pairs and unresolved
  // edges stay in the collector's ordinary next-ephemerons worklist.
  rutis_next_wave=[](MarkCompactCollector* mc) {
    auto& w=rutis_closure;
    auto& incoming=mc->weak_objects_.next_ephemerons;
    auto& deferred=mc->local_weak_objects()->next_ephemerons_local;
    if (!w.original) {
      deferred.Publish();
      w.original=&incoming;
      w.pending.Merge(incoming);
      ++w.rounds;
      w.marked=false;
    }
    RutisWave::Local batch(w.pending);
    Ephemeron edge;
    size_t visited=0;
    while (visited<1024 && batch.Pop(&edge)) {
      ++visited;
      auto result=mc->ApplyEphemeronSemantics(edge.key,edge.value);
      if (result==EphemeronResult::kUnresolved) deferred.Push(edge);
      if (result==EphemeronResult::kMarkedValue) w.marked=true;
    }
    batch.Publish();
    rutis_measures[1]+=visited;
    if (visited) ++rutis_measures[2];
    if (!w.pending.IsEmpty()) return true;
    w.original=nullptr;
    // Bound iterations. The atomic ephemeron solver remains authoritative
    // for arbitrary dependency chains, embedder edges and late roots.
    if (w.marked && w.rounds<8) return true;
    w.complete=true;
    return false;
  };
  // Only the staged, reversible epoch may take weak slots out of V8's
  // queues. The embedding restores them before plugin work or abandonment.
  rutis_stage_step = [](MarkCompactCollector* mc, uint64_t epoch) {
    DisallowGarbageCollection no_gc;
    auto& q=rutis_epoch;
    if (q.ready) return false;
    if (q.checking) return q.verify();
    auto* heap=mc->heap_;
    auto* isolate=heap->isolate();
    auto* local=mc->local_weak_objects();
    bool cells=local->js_weak_refs_local.IsLocalAndGlobalEmpty();
    if (!q.heap) {
      q.heap=heap;
      q.id=epoch;
    }
    if (cells && local->weak_cells_local.IsLocalAndGlobalEmpty()) {
      q.checking=true;
      return q.verify();
    }
    auto* b=q.acquire(cells);
    if (!b) {q.checking=true;return q.verify();}
    auto stash=[&](Tagged<HeapObject> host, ObjectSlot slot,
                   Tagged<HeapObject> target, bool keyed) {
      auto& item=b->items[b->used++];
      item.owner=host.ptr();
      item.target=0;
      if (keyed || HeapLayout::InYoungGeneration(host) ||
          HeapLayout::InYoungGeneration(target) ||
          HeapLayout::InWritableSharedSpace(target) ||
          MarkingHelper::IsMarkedOrAlwaysLive(heap,heap->marking_state(),target))
        return;
      // All slots in this batch have the same layout. Only mutate after
      // reserving an undo entry. Undefined is a read-only root.
      b->offset=slot.address()-host.ptr();
      item.target=target.ptr();
      slot.Relaxed_Store(ReadOnlyRoots(isolate).undefined_value());
      ++q.detached;
    };
    if (!cells) {
      Tagged<JSWeakRef> ref;
      while (b->used<kRutisBatch && local->js_weak_refs_local.Pop(&ref))
        stash(ref,ref->RawField(JSWeakRef::kTargetOffset),
              Cast<HeapObject>(ref->target()),false);
    } else {
      Tagged<WeakCell> cell;
      while (b->used<kRutisBatch && local->weak_cells_local.Pop(&cell))
        stash(cell,ObjectSlot(&cell->target_),cell->relaxed_target(),
              !IsUndefined(cell->relaxed_unregister_token(),isolate));
    }
    return true;
  };
  // Mirror the live-target path in ProcessJSWeakRefs. Only positive
  // marking results are stable here. Re-publish any ambiguous cells for
  // normal GC, never clear an unmarked target before the final fixpoint.
  rutis_weak_step = [](MarkCompactCollector* mc) {
    DisallowGarbageCollection no_gc;
    auto* local = mc->local_weak_objects();
    auto live = [&](Tagged<HeapObject> obj) {
      return MarkingHelper::IsMarkedOrAlwaysLive(
          mc->heap_, mc->heap_->marking_state(), obj);
    };
    constexpr size_t kBudget = 2048;
    size_t done = 0;
    // Discharge resolved WeakMap edges before the final pause. Retain
    // unresolved entries in V8's own GC-visible queue across interruptions.
    Ephemeron entry;
    while (done<kBudget && local->next_ephemerons_local.Pop(&entry)) {
      auto result=mc->ApplyEphemeronSemantics(entry.key,entry.value);
      if (result==EphemeronResult::kUnresolved) {
        local->next_ephemerons_local.Push(entry);
        break;
      }
      ++done;
      if (result==EphemeronResult::kMarkedValue) return true;
    }
    // Do not let one unresolved bridge at the front of a worklist
    // force a million resolved weak references into the final pause.
    Tagged<JSWeakRef> refs[64];
    Tagged<WeakCell> cells[64];
    size_t nr=0,nc=0;
    Tagged<JSWeakRef> ref;
    while (nr<64 && done < kBudget && local->js_weak_refs_local.Pop(&ref)) {
      auto target = Cast<HeapObject>(ref->target());
      if (!live(target)) {
        refs[nr++]=ref;
        continue;
      }
      RecordSlot(ref, ref->RawField(JSWeakRef::kTargetOffset), target);
      ++done;
    }
    Tagged<WeakCell> cell;
    while (nc<64 && done < kBudget && local->weak_cells_local.Pop(&cell)) {
      auto target = cell->relaxed_target();
      auto token = cell->relaxed_unregister_token();
      if (!live(target) || !live(token)) {
        cells[nc++]=cell;
        continue;
      }
      RecordSlot(cell, ObjectSlot(&cell->target_), target);
      RecordSlot(cell, ObjectSlot(&cell->unregister_token_), token);
      ++done;
    }
    while(nr) local->js_weak_refs_local.Push(refs[--nr]);
    while(nc) local->weak_cells_local.Push(cells[--nc]);
    rutis_weak_slots += done;
    return done == kBudget;
  };
