// Included in v8::internal by mark-compact.cc. Only the embedding thread
// knows these labels. Defer during major root scans only. No slots, labels
// or callbacks survive a return to the mutator.
namespace {
struct RutisTrial {
  Heap* heap;
  const char* tags;
  uint8_t* live;
  std::vector<Address> slots;
  size_t seen = 0;
  bool scanning = false;
  bool complete = false;
};
thread_local RutisTrial* rutis_trial = nullptr;
}  // namespace

bool RutisDeferRoot(const char* label, FullObjectSlot slot) {
  if (!rutis_trial || !rutis_trial->scanning || label == nullptr) return false;
  size_t i = reinterpret_cast<uintptr_t>(label) -
             reinterpret_cast<uintptr_t>(rutis_trial->tags);
  if (i >= rutis_trial->slots.size() || rutis_trial->slots[i]) return false;
  rutis_trial->slots[i] = slot.address();
  ++rutis_trial->seen;
  return true;
}

void RutisScanning(Heap* heap, bool on) {
  if (rutis_trial && rutis_trial->heap == heap) rutis_trial->scanning = on;
}

// Retain the backing store of very large arrays as an additional root.
// This only adds reachability. V8's large-object progress bar scans the
// elements in the incremental epoch rather than in the atomic restoration.
// A live watch may have been reached via this store. The host repeats that
// ambiguous trial without this optimization before deciding it is live.
static bool RutisPretrace(RutisTrial& trial) {
  DisallowGarbageCollection no_gc;
  RootMarkingVisitor visitor(trial.heap->mark_compact_collector());
  bool used=false;
  auto seed=[&](Tagged<Object> value) {
    if (!IsJSArray(value)) return;
    Tagged<JSArray> array=Cast<JSArray>(value);
    auto kind=array->GetElementsKind();
    if (kind!=PACKED_ELEMENTS && kind!=HOLEY_ELEMENTS) return;
    Tagged<FixedArray> store=Cast<FixedArray>(array->elements());
    if (store->ulength()<16384) return;
    Address ptr=store.ptr();
    visitor.VisitRootPointer(Root::kGlobalHandles,nullptr,FullObjectSlot(&ptr));
    used=true;
  };
  for (auto addr : trial.slots) {
    if (!addr) continue;
    Tagged<Object> value=*FullObjectSlot(addr);
    if (IsJSArray(value)) {seed(value);continue;}
    if (!IsJSObject(value)) continue;
    auto obj=Cast<JSObject>(value);
    Tagged<Map> map=obj->map();
    if (map->instance_type()!=JS_OBJECT_TYPE || !obj->HasFastProperties()) continue;
    Tagged<DescriptorArray> descs=map->instance_descriptors();
    for (InternalIndex i : map->IterateOwnDescriptors()) {
      PropertyDetails d=descs->GetDetails(i);
      if (d.location()!=PropertyLocation::kField || d.kind()!=PropertyKind::kData) continue;
      FieldIndex f=FieldIndex::ForDetails(map,d);
      if (!f.is_double()) seed(obj->RawFastPropertyAt(f));
    }
  }
  return used;
}

#include "src/heap/rutis-closure.inc"
#include "src/heap/rutis-epoch.inc"
#include "src/heap/rutis-retire.inc"

namespace {
thread_local Heap* rutis_weak_heap=nullptr;
thread_local bool rutis_ran_cleanup=false;
}

namespace {
thread_local size_t rutis_young[2]{};
}
void RutisObserveYoung(Heap* heap,bool incremental) {
  if (heap==rutis_weak_heap) ++rutis_young[incremental];
}
extern "C" __declspec(dllexport) size_t rutis_v8_young_v6(int index) {
  return std::exchange(rutis_young[index==1],0);
}
extern "C" __declspec(dllexport) size_t rutis_v8_set_v6(int action);

// An automatic major GC during a burst of cleanup callbacks can see an
// empty main queue while the concurrent marker still owns a large graph.
// Ask workers to publish before deciding to finalize this turn.
void RutisPublishIfCleaning(Heap* heap) {
  if (heap==rutis_weak_heap && heap->HasDirtyJSFinalizationRegistries() &&
      !heap->concurrent_marking()->IsStopped())
    heap->concurrent_marking()->Pause();
}

bool RutisCleanupTurn(Heap* heap) {
  if (heap!=rutis_weak_heap) return true;
  RutisBeforeJS(heap);
  if (rutis_ran_cleanup) return false;
  rutis_ran_cleanup=true;
  return true;
}

// At most one cleanup task is allowed per owner turn. Any remaining
// registries stay on the real V8 dirty list and root their holdings.
extern "C" __declspec(dllexport) int rutis_v8_weak_v3(int enable) {
  if (!v8::Isolate::TryGetCurrent()) return 0;
  auto* heap=Isolate::Current()->heap();
  if (!enable) {
    RutisBeforeJS(heap);
    RutisFlushClosure(heap);
    rutis_epoch.trim(SIZE_MAX);
    rutis_epoch.retry=0;
    rutis_epoch.assists=0;
    rutis_v8_set_v6(0);
    rutis_young[0]=rutis_young[1]=0;
  }
  if (!enable || heap!=rutis_weak_heap) RutisOwnerScope(heap,enable!=0);
  rutis_weak_heap=enable ? heap : nullptr;
  rutis_ran_cleanup=false;
  if (!heap->HasDirtyJSFinalizationRegistries()) return 0;
  heap->PostFinalizationRegistryCleanupTaskIfNeeded();
  return 1;
}

// This function is installed in MarkCompactCollector::StartMarking so
// accesses to WeakCell's private slots stay in the collector. No cell or
// handle is kept outside the engine worklists between steps.
thread_local bool (*rutis_weak_step)(MarkCompactCollector*) = nullptr;
thread_local size_t rutis_weak_slots = 0;

extern "C" __declspec(dllexport) size_t rutis_v8_slots_v3() {
  size_t result = rutis_weak_slots;
  rutis_weak_slots = 0;
  return result;
}

// Only the current isolate's already free regular pages are eligible.
// Leave zones, other isolates and the global large-page cache alone.
size_t RutisTrimPool(MemoryAllocator*);
extern "C" __declspec(dllexport) size_t rutis_v8_trim_v3() {
  return RutisTrimPool(Isolate::Current()->heap()->memory_allocator());
}

// A speculative closure, never a negative liveness decision. Only called
// at owner safepoints, never inside an allocation observer. A second root
// scan and the normal ephemeron/CppHeap fixed point remain mandatory.
bool RutisFinalizeSlice(Heap* heap,bool sampled) {
  if (heap!=rutis_weak_heap || !rutis_next_wave || rutis_trial ||
      rutis_epoch.heap || !RutisOwner(heap)) return false;
  auto* marker=heap->incremental_marking();
  if (!marker->IsMajorMarking()) return false;
  auto& w=rutis_closure;
  const auto id=marker->current_trace_id();
  if (w.trace!=id || w.owner!=heap) {
    w.release();
    w.owner=heap;
    w.trace=id;
  }
  if (w.complete) return false;
  if (++w.steps>4096) {
    ++rutis_measures[3];
    w.release();
    return false;
  }
  if (!heap->concurrent_marking()->IsStopped()) heap->concurrent_marking()->Pause();
  if (!marker->IsMajorMarkingComplete()) return true;
  DisallowGarbageCollection no_gc;
  heap->main_thread_local_heap()->marking_barrier()->PublishIfNeeded();
  if (!w.scanned) {
    // The sampled path has just scanned roots with its bridge labels.
    if (sampled) { w.scanned=true;return true; }
    RootMarkingVisitor visitor(heap->mark_compact_collector());
    heap->IterateRoots(&visitor,
        base::EnumSet<SkipRoot>{SkipRoot::kWeak,SkipRoot::kTracedHandles,
                                SkipRoot::kConservativeStack,SkipRoot::kReadOnlyBuiltins});
    w.scanned=true;
    ++rutis_measures[0];
    return true;
  }
  if (!marker->IsMajorMarkingComplete()) return true;
  if (rutis_next_wave(heap->mark_compact_collector())) return true;
  return !marker->IsMajorMarkingComplete();
}

// Run another incremental step before the normal foreground task can
// request finalization. Avoid joining an unbounded graph on a libuv turn.
extern "C" __declspec(dllexport) int rutis_v8_help_v7() {
  auto* heap=Isolate::Current()->heap();
  auto* marker=heap->incremental_marking();
  if (heap!=rutis_weak_heap || !marker->IsMajorMarking() || rutis_epoch.heap ||
      rutis_trial || rutis_epoch.retry) return 0;
  if (marker->IsMajorMarkingComplete()) {
    if (!RutisFinalizeSlice(heap,false)) return 0;
  } else {
    heap->PublishMainThreadPendingAllocations();
    marker->AdvanceForTesting(base::TimeDelta::FromMicroseconds(250),128*1024);
  }
  ++rutis_measures[4];
  return 1;
}

// 0 = returned work to the owner, 1 = completed the requested epoch,
// -1 = invalidated. A different major cycle is advanced normally, never
// sampled. If an owner cancels, V8's final root scan sees all strong handles.
extern "C" __declspec(dllexport) int rutis_v8_step_v4(
    const char* tags, uint8_t* live, size_t count, uint64_t* epoch, int* pretrace,
    size_t roots) {
  static thread_local uint64_t confirmed_epoch = 0;
  auto* isolate = v8::Isolate::TryGetCurrent();
  if (!isolate || !epoch || (count && (!tags || !live)) || rutis_trial)
    return -1;
  auto* heap = Isolate::Current()->heap();
  auto* marker = heap->incremental_marking();
  auto& q=rutis_epoch;
  const bool staging=count && pretrace && *pretrace==-1;
  if (q.heap && (q.id!=*epoch || q.heap!=heap || (count && !staging)))
    q.cancel();
  RutisTrial trial{heap, tags, live, std::vector<Address>(count, 0)};
  if (marker->IsMinorMarking()) {
    heap->CollectGarbage(NEW_SPACE,GarbageCollectionReason::kFinalizeMinorMSForMajorGC);
    return *epoch ? -1 : 0;
  }
  if (marker->IsStopped()) {
    if (*epoch || !marker->CanAndShouldBeStarted()) return -1;
    // StartIncrementalMarking otherwise joins every unswept old page
    // in the next owner turn. Cooperate with V8's concurrent sweepers in
    // bounded batches before taking the irreversible start safepoint.
    auto* sweeper=heap->sweeper();
    if (sweeper->major_sweeping_in_progress() &&
        !sweeper->IsSweepingDoneForSpace(OLD_SPACE)) {
      sweeper->ParallelSweepSpace(OLD_SPACE,
          Sweeper::SweepingMode::kLazyOrConcurrent, 4);
      return 0;
    }
    isolate->ClearKeptObjects();
    // A concurrent optimizer can retain old receiver handles indefinitely
    // when the application no longer executes this function. Release the
    // compiler jobs on explicit cleanup, never on a read-only probe.
    if (!count || (pretrace && *pretrace == -1))
      Isolate::Current()->AbortConcurrentOptimization(BlockingBehavior::kDontBlock);
    rutis_trial = count ? &trial : nullptr;
    // Avoid forcing synchronous whole-space compaction on very large
    // post-commit heaps. Regular sweeping and V8's own policy still run.
    const bool reduce = !count && heap->SizeOfObjects() < 32 * 1024 * 1024;
    heap->StartIncrementalMarking(reduce ? GCFlag::kReduceMemoryFootprint : GCFlag::kNoFlags,
                                  GarbageCollectionReason::kExternalFinalize);
    rutis_trial = nullptr;
    if (!marker->IsMajorMarking() || trial.seen != count) return -1;
    confirmed_epoch = 0;
    *epoch = marker->current_trace_id();
    return 0;
  }
  if (!marker->IsMajorMarking()) return -1;
  const bool own = *epoch && marker->current_trace_id() == *epoch;
  if (*epoch && !own) return -1;
  // An empty local queue can mean that a worker owns the remaining
  // graph. Preempt it at its yield point and check the published work
  // again instead of implicitly joining a long traversal in the pause.
  if (marker->IsMajorMarkingComplete() && !heap->concurrent_marking()->IsStopped())
    heap->concurrent_marking()->Pause();
  if (!marker->IsMajorMarkingComplete()) {
    heap->PublishMainThreadPendingAllocations();
    // Public entry point for one Step(kV8). Does not request finalization
    // on allocation, execute libuv jobs, or run an atomic GC.
    marker->AdvanceForTesting(base::TimeDelta::FromMicroseconds(500), 256 * 1024);
    return 0;
  }
  // Revisit real roots after concurrent convergence, before the final
  // pause. Newly discovered edges and conservative array stores return
  // to the ordinary incremental worklist. No unmarked bit proves death.
  if (own && confirmed_epoch != *epoch) {
    DisallowGarbageCollection no_gc;
    rutis_trial = count ? &trial : nullptr;
    trial.scanning = true;
    marker->MarkRootsForTesting();
    rutis_trial = nullptr;
    if (trial.seen!=count) return -1;
    if (pretrace && *pretrace==1 && count) {
      bool all_live=roots<count;
      for (size_t i=roots; i<count && all_live; ++i) {
        Tagged<Object> obj=*FullObjectSlot(trial.slots[i]);
        all_live=IsHeapObject(obj) && MarkingHelper::IsMarkedOrAlwaysLive(
            heap,heap->marking_state(),Cast<HeapObject>(obj));
      }
      // A token already marked by independent roots cannot be a false
      // positive introduced by the array store. Avoid a redundant major GC.
      if (RutisPretrace(trial)) *pretrace=all_live ? 3 : 2;
    }
    confirmed_epoch=*epoch;
    ++rutis_confirmations;
    return 0;
  }
  if (RutisFinalizeSlice(heap,own && count)) return 0;
  if (own && staging && heap==rutis_weak_heap && RutisOwner(heap) &&
      rutis_stage_step && heap->concurrent_marking()->IsStopped() &&
      rutis_stage_step(heap->mark_compact_collector(),*epoch)) return 0;
  if (heap==rutis_weak_heap && rutis_weak_step && heap->concurrent_marking()->IsStopped() &&
      rutis_weak_step(heap->mark_compact_collector())) return 0;
  // The owner can stage the next collection after an exact negative
  // trial. Leave all roots strong and return before the irreversible
  // transition. Cancellation takes the normal final root scan.
  if (own && count && pretrace && *pretrace == -1) return 2;
  rutis_trial = own && count ? &trial : nullptr;
  if (q.heap) {
    if (own && !count && q.ready) q.permit_gc=true;
    else q.cancel();
  }
  heap->FinalizeIncrementalMarkingAtomically(
      GarbageCollectionReason::kExternalFinalize);
  rutis_trial = nullptr;
  if (!own) return 0;
  return !count || trial.complete ? 1 : -1;
}

// Interrupt a reversible trial while bridge roots are still strongly held.
// 1 = undo more blocks, 2 = trace more strong roots, 0 = safe to resume.
// No untraced root becomes a death decision. Reentry always retains the
// synchronous before-JS and before-GC backstops.
extern "C" __declspec(dllexport) int rutis_v8_resume_v6(uint64_t id,int phase) {
  auto& q=rutis_epoch;
  auto* heap=Isolate::Current()->heap();
  auto* marker=heap->incremental_marking();
  if (!id || heap!=rutis_weak_heap || !marker->IsMajorMarking() ||
      id!=marker->current_trace_id()) return 0;
  if (phase!=2) {
    if (q.heap!=heap || q.id!=id) return 0;
    if (q.undo(1)) return 1;
    marker->MarkRootsForTesting();
    q.retry=id;
    q.retries=0;
    return 2;
  }
  // This GC lost its trial status. Keep the bridge roots in the root
  // set, advance marking, then resolve positive weak edges by budget.
  if (marker->IsMajorMarkingComplete() && !heap->concurrent_marking()->IsStopped())
    heap->concurrent_marking()->Pause();
  if (!marker->IsMajorMarkingComplete()) {
    heap->PublishMainThreadPendingAllocations();
    marker->AdvanceForTesting(base::TimeDelta::FromMicroseconds(350),256*1024);
    return 2;
  }
  if (rutis_weak_step && heap->concurrent_marking()->IsStopped() &&
      rutis_weak_step(heap->mark_compact_collector())) return 2;
  return 0;
}

// Allocations and foreground tasks can finish a major collection before
// the embedding gets its next idle turn. Help the cancelled cycle here,
// too. A forced collection (including allocation failure) always wins.
bool RutisRetrySlice(Heap* heap) {
  auto& q=rutis_epoch;
  if (!q.retry || heap!=rutis_weak_heap) return false;
  if (++q.retries<=4096 && rutis_v8_resume_v6(q.retry,2)==2) {
    ++q.assists;
    return true;
  }
  q.retry=0;
  return false;
}

extern "C" __declspec(dllexport) int rutis_v8_step_v2(
    const char* tags, uint8_t* live, size_t count, uint64_t* epoch, int* pretrace) {
  return rutis_v8_step_v4(tags,live,count,epoch,pretrace,count);
}

// Exact Smi storage has no descriptors or interceptors. Never invoke
// property access while validating a window. A hole rejects the whole page.
extern "C" int rutis_v8_dense_v2(v8::Local<v8::Value> value, int32_t* out) {
  DisallowGarbageCollection no_gc;
  auto obj = v8::Utils::OpenDirectHandle(*value);
  if (!IsJSArray(*obj)) return -1;
  Tagged<JSArray> array = Cast<JSArray>(*obj);
  auto kind = array->GetElementsKind();
  if (kind != PACKED_SMI_ELEMENTS && kind != HOLEY_SMI_ELEMENTS) return -1;
  if (!IsSmi(array->length())) return -1;
  int n = Smi::ToInt(array->length());
  if (n < 0 || n > 1024) return -1;
  auto elements = Cast<FixedArray>(array->elements());
  if (static_cast<uint32_t>(n) > elements->ulength()) return -1;
  for (int i = 0; i < n; ++i) {
    auto item = elements->get(i);
    if (!IsSmi(item)) return -1;
    out[i] = Smi::ToInt(item);
  }
  return n;
}
