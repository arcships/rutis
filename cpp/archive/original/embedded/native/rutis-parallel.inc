  // Final target slots cannot refer to evacuated memory. Consume segments
  // in parallel once liveness is fixed, and serialize only registry writes
  // and cells participating in the unregister-token map. V8 owns these
  // worklists and joins all jobs before any relocation or mutator entry.
  using Cells = decltype(weak_objects_.weak_cells);
  using Refs = decltype(weak_objects_.js_weak_refs);
  Cells keyed;
  constexpr int kParts = kRutisParts;
  auto* epoch=rutis_epoch.heap==heap_ ? &rutis_epoch : nullptr;
  CHECK(!epoch || epoch->ready);
  std::array<std::vector<Tagged<JSFinalizationRegistry>>,kParts> dirty;
  auto finish_js_weak = MakeParallelItem("ProcessJSWeakRefs",
      [this,&keyed,&dirty](ParallelItem*, JobDelegate* delegate) {
        TRACE_GC1(heap_->tracer(), GCTracer::Scope::MC_CLEAR_JS_WEAK_REFERENCES,
                  delegate);
        auto record = [](Tagged<HeapObject> host, ObjectSlot slot,
                         Tagged<HeapObject> value) {
          RecordSlot<ObjectSlot, RecordYoungSlot::kYes>(host,slot,value);
        };
        for (auto& entries : dirty) {
          for (auto fr : entries) {
            if (!fr->scheduled_for_cleanup())
              heap_->EnqueueDirtyJSFinalizationRegistry(fr,record,SKIP_WRITE_BARRIER_FOR_GC);
            fr->set_flags(fr->flags() | kRutisRestart);
          }
        }
        weak_objects_.weak_cells.Merge(keyed);
        ProcessJSWeakRefs(delegate);
      });
  finish_js_weak.DependsOn(process_all_weak_references);
  if (epoch || (RutisOwner(heap_) && (weak_objects_.js_weak_refs.Size() >= 128 ||
                            weak_objects_.weak_cells.Size() >= 128))) {
    local_weak_objects()->js_weak_refs_local.Publish();
    local_weak_objects()->weak_cells_local.Publish();
    for (int i = 0; i < kParts; ++i) {
      auto* worker = MakeParallelItem("RutisWeakSlots",
          [this,i,&keyed,&dirty,epoch](ParallelItem*,JobDelegate*) {
            if (epoch) epoch->finish(i,dirty[i]);
            auto* isolate=heap_->isolate();
            auto undefined=ReadOnlyRoots(isolate).undefined_value();
            auto dead=[&](Tagged<HeapObject> value) {
              return MarkingHelper::IsUnmarkedAndNotAlwaysLive(
                  heap_, non_atomic_marking_state_, value);
            };
            Refs::Local refs(weak_objects_.js_weak_refs);
            Tagged<JSWeakRef> ref;
            while (refs.Pop(&ref)) {
              auto target=Cast<HeapObject>(ref->target());
              if (dead(target)) ref->set_target(undefined,SKIP_WRITE_BARRIER);
              else RecordSlot(ref,ref->RawField(JSWeakRef::kTargetOffset),target);
            }
            Cells::Local cells(weak_objects_.weak_cells), later(keyed);
            Tagged<WeakCell> cell;
            while (cells.Pop(&cell)) {
              if (!IsUndefined(cell->unregister_token(),isolate)) {
                later.Push(cell);
                continue;
              }
              auto target=Cast<HeapObject>(cell->target());
              if (dead(target)) {
                cell->set_target(undefined,SKIP_WRITE_BARRIER);
                auto fr=cell->finalization_registry();
                if (dirty[i].empty() || dirty[i].back()!=fr) dirty[i].push_back(fr);
              } else RecordSlot(cell,ObjectSlot(&cell->target_),target);
            }
            later.Publish();
          }).DependsOn(process_all_weak_references).Enqueue(parallel_clearing_job);
      finish_js_weak.DependsOn(worker);
    }
  }
  finish_js_weak.Enqueue(parallel_clearing_job);