"""Apply the native trial hooks to the exact source versions from build.ps1."""
from pathlib import Path
import argparse
import shutil
root=Path(__file__).resolve().parent

def inject(path,changes):
    s=path.read_text(encoding='utf8')
    if path.name=='mark-compact.cc':
        s=s.replace('was_marked_incrementally ? nullptr : rutis_trial;',
                    'was_marked_incrementally && rutis_trial && rutis_trial->heap == heap_ ? rutis_trial : nullptr;')
    if path.name=='gc.c':
        # Upgrade an existing v3 tree as well as a clean checkout.
        s=s.replace('if (generation==NUM_GENERATIONS-1 && rutis_auto_page(gcstate)) {',
                    'if (generation>=1 && rutis_auto_page(gcstate) && generation==NUM_GENERATIONS-1) {')
    for old,new in changes:
        if new in s: continue
        if s.count(old)!=1: raise ValueError(f'unrecognized engine source in {path}: {old!r}')
        s=s.replace(old,new)
    if path.read_text(encoding='utf8') != s:
        path.write_text(s,encoding='utf8')

def stage(name, dest):
    path=dest/name
    if not path.exists() or path.read_bytes() != (root/name).read_bytes():
        shutil.copyfile(root/name,path)

def node(tree):
    src=tree/'deps/v8/src'
    for f in ['rutis-trial.inc','rutis-remark.inc','rutis-weak.inc','rutis-retire.inc','rutis-parallel.inc','rutis-epoch.inc','rutis-pages.inc']:
        stage(f,src/'heap')
    stage('rutis-set.inc',src/'runtime')
    inject(src/'runtime/runtime-collections.cc',[
        ('#include "src/heap/factory.h"', '#include "src/heap/factory.h"\n#include "src/handles/global-handles.h"'),
        ('namespace internal {', 'namespace internal {\n#include "src/runtime/rutis-set.inc"'),
        ('Handle<OrderedHashSet> table(Cast<OrderedHashSet>(holder->table()), isolate);\n  MaybeHandle<OrderedHashSet>',
         '''Handle<OrderedHashSet> table(Cast<OrderedHashSet>(holder->table()), isolate);
  if (RutisPublishSet(isolate,*holder,*table))
    return ReadOnlyRoots(isolate).undefined_value();
  MaybeHandle<OrderedHashSet>'''),
        ('  holder->set_table(*table);\n  return ReadOnlyRoots(isolate).undefined_value();\n}\n\nRUNTIME_FUNCTION(Runtime_SetShrink)',
         '''  holder->set_table(*table);
  RutisWatchSet(isolate,*table);
  return ReadOnlyRoots(isolate).undefined_value();
}

RUNTIME_FUNCTION(Runtime_SetShrink)''')])
    inject(src/'heap/minor-mark-sweep.cc',[
        ('void MinorMarkSweepCollector::MarkLiveObjects() {',
         '''void RutisObserveYoung(Heap*,bool);
void MinorMarkSweepCollector::MarkLiveObjects() {'''),
        ('  if (!was_marked_incrementally) {\n    StartMarking(false);',
         '''  RutisObserveYoung(heap_,was_marked_incrementally);
  if (!was_marked_incrementally) {
    StartMarking(false);''')])
    inject(src/'heap/concurrent-marking.cc',[
        ('if (delegate->ShouldYield()) {\n          TRACE_GC_NOTE("ConcurrentMarking::RunMinor Preempted");',
         '''// Yield through V8's own publication path. Never stop a joining
        // thread or defer the atomic closure of a minor collection.
        if (delegate->ShouldYield() ||
            (marking_mode==YoungGenerationMarkingVisitationMode::kConcurrent &&
             !delegate->IsJoiningThread() && marked_bytes>=256*KB)) {
          TRACE_GC_NOTE("ConcurrentMarking::RunMinor Preempted");''')])
    stage('rutis-reserve.inc',src/'heap')
    stage('rutis-closure.inc',src/'heap')
    inject(src/'heap/memory-allocator.cc',[
        ('namespace v8::internal {','namespace v8::internal {\n#include "src/heap/rutis-reserve.inc"'),
        ('  if (IsPagePoolSupportedForLargeSpace(space)) {\n    chunk_info =',
         '''  if (IsPagePoolSupportedForLargeSpace(space) &&
      !(space->identity()==LO_SPACE && rutis_region &&
        rutis_region->matches(isolate_->heap(),object_size))) {
    chunk_info ='''),
        ('  VirtualMemory reservation(page_allocator, chunk_size, page_allocation_hint,\n                            alignment, permissions);',
         '''  VirtualMemory reservation;
  if (space==LO_SPACE && executable==NOT_EXECUTABLE &&
      rutis_region && rutis_region->matches(isolate_->heap(),area_size) &&
      rutis_region->bytes==chunk_size && !hint.MayGrow()) {
    reservation=std::move(rutis_region->region);
    rutis_region->receipt=reservation.address()+rutis_region->offset;
  } else {
    reservation=VirtualMemory(page_allocator,chunk_size,page_allocation_hint,
                              alignment,permissions);
  }''')])
    inject(src/'heap/factory-base.cc',[
        ('  MemsetTagged(array->RawFieldOfFirstElement(), *filler, length);',
         '''  extern bool RutisAcceptBacking(Address,size_t);
  if (map->instance_type()!=ORDERED_HASH_SET_TYPE || allocation!=AllocationType::kOld ||
      !RutisAcceptBacking(array->address(),length))
    MemsetTagged(array->RawFieldOfFirstElement(), *filler, length);''')])
    inject(src/'heap/incremental-marking.cc',[
        ('  Step(GetMaxDuration(StepOrigin::kTask), max_bytes_to_process,\n       StepOrigin::kTask);',
         '''  Step(GetMaxDuration(StepOrigin::kTask), max_bytes_to_process,
       StepOrigin::kTask);
  extern bool RutisFinalizeSlice(Heap*,bool);
  if (IsMajorMarkingComplete() && RutisFinalizeSlice(heap(),false)) return;'''),
        ('  DCHECK(!heap_->always_allocate());\n  AdvanceOnAllocation();',
         '''  DCHECK(!heap_->always_allocate());
  AdvanceOnAllocation();
  extern bool RutisFinalizeSlice(Heap*,bool);
  if (major_collection_requested_via_stack_guard_ && IsMajorMarkingComplete() &&
      RutisFinalizeSlice(heap(),false)) return;''')])
    inject(src/'heap/mark-compact.cc',[
        ("    // How many pages we will allocated for the evacuated objects",
         '''    // Select a bounded prefix for this major epoch. V8 owns the remaining
    // pages unchanged. Recompute eligibility after intervening mutations
    // and sweeping instead of retaining raw candidate addresses.
    if (heap_==rutis_weak_heap && in_standard_path && !reduce_memory &&
        space->identity()==OLD_SPACE) {
      int keep=0;
      size_t bytes=0;
      while (keep<candidate_count && keep<4 &&
             bytes+pages[keep].first<=384*KB) {
        bytes+=pages[keep++].first;
      }
      rutis_measures[5]+=candidate_count-keep;
      candidate_count=keep;
      total_live_bytes=bytes;
    }
    // How many pages we will allocated for the evacuated objects'''),
        ("    for (int i = 0; i < candidate_count; i++) {\n      AddEvacuationCandidate(pages[i].second);",
         '''    if (heap_==rutis_weak_heap && in_standard_path && !reduce_memory &&
        space->identity()==OLD_SPACE) {
      rutis_measures[6]+=candidate_count;
      rutis_measures[7]=std::max(rutis_measures[7],size_t(candidate_count));
    }
    for (int i = 0; i < candidate_count; i++) {
      AddEvacuationCandidate(pages[i].second);'''),
        ("  PinPreciseRootsIfNeeded();\n\n  // Evacuation of new space",
         '''  PinPreciseRootsIfNeeded();
  size_t copied_young=0;

  // Evacuation of new space'''),
        ("    if (ShouldMovePage(page, live_bytes_on_page, memory_reduction_mode) ||\n        force_page_promotion) {",
         '''    bool promote=ShouldMovePage(page, live_bytes_on_page, memory_reduction_mode) ||
        force_page_promotion;
    if (heap_==rutis_weak_heap && !promote && v8_flags.minor_ms &&
        !heap_->ShouldReduceMemory() && !page->never_evacuate()) {
      // An entire page can change generations without forwarding the
      // individual objects. Only use V8's existing promotion path when
      // the old generation has room for the whole page.
      if (copied_young+live_bytes_on_page>128*KB &&
          heap_->CanExpandOldGeneration(page->area_size())) {
        promote=true;
        ++rutis_measures[8];
      } else copied_young+=live_bytes_on_page;
    }
    if (promote) {'''),
        ("    live_bytes += page->live_bytes();\n    evacuation_items.emplace_back(ParallelWorkItem{}, page);",
         '''    live_bytes += page->live_bytes();
    if (heap_==rutis_weak_heap) {
      ++rutis_measures[9];
      rutis_measures[10]+=page->live_bytes();
    }
    evacuation_items.emplace_back(ParallelWorkItem{}, page);'''),
        ("    EvacuatePrologue();\n  }\n\n  {",
         '''    EvacuatePrologue();
  }
  auto rutis_copy=base::TimeTicks::Now();

  {'''),
        ("  UpdatePointersAfterEvacuation();",
         '''  auto rutis_fix=base::TimeTicks::Now();
  UpdatePointersAfterEvacuation();
  auto rutis_done=base::TimeTicks::Now();
  if (heap_==rutis_weak_heap) {
    rutis_move_times[0]=(rutis_fix-rutis_copy).InMicroseconds();
    rutis_move_times[1]=(rutis_done-rutis_fix).InMicroseconds();
  }'''),
        ("    EvacuateEpilogue();\n  }",
         '''    EvacuateEpilogue();
  }
  if (heap_==rutis_weak_heap)
    rutis_move_times[2]=(base::TimeTicks::Now()-rutis_done).InMicroseconds();'''),
        ("  for (NormalPage* page : aborted_evacuation_candidates_due_to_running_code_) {",
         '''  if (heap_==rutis_weak_heap) rutis_measures[11]+=copied_young;
  for (NormalPage* page : aborted_evacuation_candidates_due_to_running_code_) {''')])
    stage('rutis-node.inc',tree/'src')
    inject(tree/'src/js_native_api_v8.h',[
        ('  uint32_t refcount() const { return refcount_; }',
         '  uint32_t refcount() const { return refcount_; }\n  void RutisLabel(const char* label) { persistent_.AnnotateStrongRetainer(label); }')])
    inject(tree/'src/js_native_api_v8.cc',[
        ('#include "js_native_api_v8.h"', '#include "js_native_api_v8.h"\n#include "rutis-node.inc"')])
    inject(src/'handles/global-handles.cc',[
        ('void GlobalHandles::IterateStrongRoots(RootVisitor* v) {',
         'bool RutisDeferRoot(const char*, FullObjectSlot);\n\nvoid GlobalHandles::IterateStrongRoots(RootVisitor* v) {'),
        ('if (node->IsStrongRetainer()) {\n      v->VisitRootPointer(Root::kGlobalHandles, node->label(),\n                          node->location());\n    }\n  }\n}\n\nvoid GlobalHandles::IterateWeakRoots',
         'if (node->IsStrongRetainer()) {\n      if (node->label() && RutisDeferRoot(node->label(), node->location())) continue;\n      v->VisitRootPointer(Root::kGlobalHandles, node->label(),\n                          node->location());\n    }\n  }\n}\n\nvoid GlobalHandles::IterateWeakRoots')])
    inject(src/'objects/elements.cc',[
        ('namespace internal {\n\nSTART_PROHIBIT_SIGN_CONVERSION()',
         'namespace internal {\nbool RutisPretenureStorage(Heap*);\n\nSTART_PROHIBIT_SIGN_CONVERSION()'),
        ('      new_elements = isolate->factory()->NewFixedArray(capacity);',
         '''      // A pre-sized, empty, holey array can have megabytes of tagged
      // holes. Avoid a full young large-object scan on the next scavenge.
      // No existing elements are copied without an old-to-young barrier.
      bool pretenure = capacity >= (4u * 1024 * 1024 / kTaggedSize) &&
          old_elements->ulength() == 0 && src_index == 0 && dst_index == 0 &&
          IsJSArray(*object) && IsHoleyElementsKind(kind()) &&
          RutisPretenureStorage(isolate->heap());
      new_elements = isolate->factory()->NewFixedArray(
          capacity, pretenure ? AllocationType::kOld : AllocationType::kYoung);''')])
    inject(src/'execution/execution.cc',[
        ('namespace internal {\n\nnamespace {',
         'namespace internal {\nvoid RutisBeforeJS(Heap*);\n\nnamespace {'),
        ('                                                 const InvokeParams& params) {',
         '''                                                 const InvokeParams& params) {
  RutisBeforeJS(isolate->heap());''')])
    inject(src/'heap/memory-allocator.cc',[
        ('void MemoryAllocator::ReleaseDelayedPages() {',
         '#include "src/heap/rutis-pages.inc"'),
        ('void MemoryAllocator::TearDown() {',
         'void MemoryAllocator::TearDown() {\n  ReleaseDelayedPages();')])
    inject(src/'heap/heap.cc',[
        ('  CHECK(isolate_->IsOnCentralStack());\n  // Any handles that are created during GC',
         '''  CHECK(isolate_->IsOnCentralStack());
  extern void RutisBeforeGC(Heap*, bool);
  RutisBeforeGC(this, space==OLD_SPACE && gc_reason==GarbageCollectionReason::kExternalFinalize);
  // Any handles that are created during GC''')])
    inject(src/'heap/incremental-marking.cc',[
        ('void IncrementalMarking::AdvanceAndFinalizeIfComplete() {',
         '''bool RutisRetrySlice(Heap*);
void IncrementalMarking::AdvanceAndFinalizeIfComplete() {
  if (RutisRetrySlice(heap())) return;'''),
        ('void IncrementalMarking::AdvanceAndFinalizeIfNecessary() {\n  if (!IsMajorMarking()) return;',
         '''void IncrementalMarking::AdvanceAndFinalizeIfNecessary() {
  if (!IsMajorMarking()) return;
  if (RutisRetrySlice(heap())) return;'''),
        ('  if (IsMajorMarkingComplete() && !ShouldWaitForTask() &&',
         '''  if (IsMajorMarkingComplete() && RutisRetrySlice(heap())) return;
  if (IsMajorMarkingComplete() && !ShouldWaitForTask() &&'''),
        ('  if (IsMajorMarkingComplete()) {\n    heap()->FinalizeIncrementalMarkingAtomically(',
         '''  extern void RutisPublishIfCleaning(Heap*);
  if (IsMajorMarkingComplete()) RutisPublishIfCleaning(heap());
  if (IsMajorMarkingComplete()) {
    heap()->FinalizeIncrementalMarkingAtomically('''),
        ('  if (major_collection_requested_via_stack_guard_ && IsMajorMarkingComplete()) {',
         '''  extern void RutisPublishIfCleaning(Heap*);
  if (major_collection_requested_via_stack_guard_ && IsMajorMarkingComplete())
    RutisPublishIfCleaning(heap());
  if (major_collection_requested_via_stack_guard_ && IsMajorMarkingComplete()) {'''),
        ('void IncrementalMarking::MarkRoots() {',
         'void RutisScanning(Heap*, bool);\nvoid IncrementalMarking::MarkRoots() {'),
        ('    TRACE_GC(heap()->tracer(), GCTracer::Scope::MC_MARK_ROOTS);\n    MarkRoots();',
         '    TRACE_GC(heap()->tracer(), GCTracer::Scope::MC_MARK_ROOTS);\n    RutisScanning(heap(), true);\n    MarkRoots();\n    RutisScanning(heap(), false);')])
    inject(src/'objects/js-weak-refs.cc',[
        ('  while (finalization_registry->NeedsCleanup()) {',
         '''  // Cleanup tasks requeue a registry with unprocessed holdings.
  int rutis_budget = 128;
  while (rutis_budget-- && finalization_registry->NeedsCleanup()) {''')])
    inject(src/'heap/finalization-registry-cleanup-task.cc',[
        ('  heap_->set_is_finalization_registry_cleanup_task_posted(false);',
         '''  heap_->set_is_finalization_registry_cleanup_task_posted(false);
  extern bool RutisCleanupTurn(Heap*);
  if (!RutisCleanupTurn(heap_)) return;'''),
        ('  InvokeFinalizationRegistryCleanupFromTask(native_context,\n                                            finalization_registry);\n  if (finalization_registry->NeedsCleanup() &&',
         '''  extern bool RutisRetireCells(Heap*, Tagged<JSFinalizationRegistry>);
  bool more = RutisRetireCells(heap_, *finalization_registry);
  if (finalization_registry->NeedsCleanup()) {
    InvokeFinalizationRegistryCleanupFromTask(native_context,
                                              finalization_registry);
  }
  if ((more || finalization_registry->NeedsCleanup()) &&''')])
    inject(src/'heap/memory-pool.cc',[
        ('namespace v8::internal {', '''namespace v8::internal {
namespace {
thread_local size_t* rutis_pages_freed=nullptr;
}
size_t RutisTrimPool(MemoryAllocator* allocator) {
  size_t count=0;
  rutis_pages_freed=&count;
  allocator->ReleasePooledChunksImmediately();
  rutis_pages_freed=nullptr;
  return count;
}'''),
        ('  local_pools_.erase(isolate);\n}', '''  if (rutis_pages_freed) {
    auto it=local_pools_.find(isolate);
    if (it==local_pools_.end()) return;
    auto& pages=it->second;
    while (!pages.empty() && *rutis_pages_freed<16) {
      pages.pop_back();
      ++*rutis_pages_freed;
    }
    if (!pages.empty()) return;
  }
  local_pools_.erase(isolate);
}'''),
        ('  page_pool_.ReleaseLocal(isolate);', '''  page_pool_.ReleaseLocal(isolate);
  if (rutis_pages_freed) return;''')])
    inject(src/'heap/mark-compact.cc',[
        ('  heap_->memory_allocator()->ReleaseDelayedPages();',
         '''  if (rutis_large_epoch) {
    extern void RutisDeferPages(MemoryAllocator*);
    RutisDeferPages(heap_->memory_allocator());
    rutis_large_epoch=false;
  } else {
    heap_->memory_allocator()->ReleaseDelayedPages();
  }'''),
        ('  MarkLiveObjects();\n\n  if (auto* cpp_heap',
         '''  auto rutis_begin = base::TimeTicks::Now();
  MarkLiveObjects();
  auto rutis_live = base::TimeTicks::Now();

  if (auto* cpp_heap'''),
        ('  ClearNonLiveReferences();\n  VerifyMarking();',
         '''  ClearNonLiveReferences();
  auto rutis_clear = base::TimeTicks::Now();
  VerifyMarking();'''),
        ('  VerifyMarking();\n\n  if (auto* cpp_heap', '''  VerifyMarking();
  if (rutis_epoch.heap==heap_) rutis_epoch.publish();

  if (auto* cpp_heap'''),
        ('  Sweep();\n  Evacuate();\n  Finish();',
         '''  Sweep();
  auto rutis_sweep = base::TimeTicks::Now();
  Evacuate();
  Finish();
  if (rutis_weak_heap == heap_) {
    rutis_phase_us[0]=(rutis_live-rutis_begin).InMicroseconds();
    rutis_phase_us[1]=(rutis_clear-rutis_live).InMicroseconds();
    rutis_phase_us[2]=(rutis_sweep-rutis_clear).InMicroseconds();
    rutis_phase_us[3]=(base::TimeTicks::Now()-rutis_sweep).InMicroseconds();
  }'''),
        ('''  MakeParallelItem("ProcessJSWeakRefs",
                   [this](ParallelItem*, JobDelegate* delegate) {
                     TRACE_GC1(heap_->tracer(),
                               GCTracer::Scope::MC_CLEAR_JS_WEAK_REFERENCES,
                               delegate);
                     ProcessJSWeakRefs(delegate);
                   })
      // Both tasks access the dirty_js_finalization_registries_list.
      // ProcessAllWeakReferences() iterates/updates it and ProcessJSWeakRefs()
      // loads it for posting the cleanup task.
      .DependsOn(process_all_weak_references)
      .Enqueue(parallel_clearing_job);''',
         '  #include "src/heap/rutis-parallel.inc"'),
        ('void MarkCompactCollector::ProcessJSWeakRefs(JobDelegate* delegate) {',
         '''void MarkCompactCollector::ProcessJSWeakRefs(JobDelegate* delegate) {
  const bool rutis_defer = RutisOwner(heap_);'''),
        ('      weak_cell->Nullify(isolate, gc_notify_updated_slot);\n      DCHECK(finalization_registry->NeedsCleanup());',
         '''      if (rutis_defer) {
        // No pointer to a dead or evacuated target may survive this pause.
        weak_cell->set_target(ReadOnlyRoots(isolate).undefined_value(),
                              SKIP_WRITE_BARRIER);
        if (!(finalization_registry->flags() & kRutisRestart))
          finalization_registry->set_flags(finalization_registry->flags() | kRutisRestart);
      } else {
        weak_cell->Nullify(isolate, gc_notify_updated_slot);
        DCHECK(finalization_registry->NeedsCleanup());
      }'''),
        ('  // The state for background thread is saved here and maintained for the whole',
         '  #include "src/heap/rutis-weak.inc"\n  // The state for background thread is saved here and maintained for the whole'),
        ('#include "src/heap/mark-compact.h"', '#include "src/heap/mark-compact.h"\n#include "src/api/api-inl.h"\n#include "src/objects/js-array-inl.h"'),
        ('namespace v8 {\nnamespace internal {','namespace v8 {\nnamespace internal {\n#include "src/heap/rutis-trial.inc"'),
        ('#include "src/heap/rutis-trial.inc"',
         '''#include "src/heap/rutis-trial.inc"
bool RutisPretenureStorage(Heap* heap) { return heap==rutis_weak_heap; }'''),
        ('  RootMarkingVisitor root_visitor(this);\n\n  {\n    TRACE_GC(heap_->tracer(), GCTracer::Scope::MC_MARK_ROOTS);\n    MarkRoots(&root_visitor);',
         '''  RootMarkingVisitor root_visitor(this);
  RutisTrial* trial = was_marked_incrementally && rutis_trial && rutis_trial->heap == heap_ ? rutis_trial : nullptr;

  {
    TRACE_GC(heap_->tracer(), GCTracer::Scope::MC_MARK_ROOTS);
    if (trial) {
      trial->scanning = true;
      trial->seen = 0;
      std::fill(trial->slots.begin(), trial->slots.end(), 0);
    }
    MarkRoots(&root_visitor);
    if (trial) trial->scanning = false;'''),
        ('    MarkTransitiveClosure();\n    CHECK(local_marking_worklists_->IsEmpty());',
         '    #include "src/heap/rutis-remark.inc"\n    MarkTransitiveClosure();\n    CHECK(local_marking_worklists_->IsEmpty());')])

def python(tree):
    stage('rutis-python.inc',tree/'Python')
    inject(tree/'Objects/weakrefobject.c',[
        ('            handle_callback((PyWeakReference *)weakref, callback);',
         '''#ifndef Py_GIL_DISABLED
            extern void _PyRutisSpentRef(PyObject *);
            _PyRutisSpentRef(weakref);
#endif
            handle_callback((PyWeakReference *)weakref, callback);''')])
    inject(tree/'Objects/listobject.c',[
        ('    PyObject_GC_UnTrack(op);\n    if (op->ob_item != NULL) {',
         '''    PyObject_GC_UnTrack(op);
#ifndef Py_GIL_DISABLED
    extern int _PyRutisDetachList(PyListObject *);
    if (PyList_CheckExact(op) && Py_SIZE(op)>=4096 && op->ob_item)
        _PyRutisDetachList(op);
#endif
    if (op->ob_item != NULL) {''')])
    inject(tree/'Python/gc.c',[
        ('    if (generation == GENERATION_AUTO) {',
         '    int rutis_page=0;\n    Py_ssize_t rutis_moved=0;\n    if (generation == GENERATION_AUTO) {'),
        ('        generation = gc_select_generation(gcstate);',
         '''        generation = gc_select_generation(gcstate);
        if (generation>=1 && rutis_auto_page(gcstate) && generation==NUM_GENERATIONS-1) {
            rutis_page=gcstate->generations[1].count>gcstate->generations[1].threshold;
            generation=rutis_page ? 1 : 0;
        }'''),
        ('    deduce_unreachable(young, &unreachable);',
         '''    if (rutis_page) rutis_moved=rutis_rotate_old(old,young);
    if (generation==NUM_GENERATIONS-1 && rutis_gc==gcstate)
        rutis_grace=rutis_pages=0;
    deduce_unreachable(young, &unreachable);'''),
        ('            gcstate->long_lived_pending += gc_list_size(young);',
         '''            Py_ssize_t promoted=gc_list_size(young)-rutis_moved;
            if (promoted>0) gcstate->long_lived_pending += promoted;'''),
        ('/* Handle objects that may have resurrected',
        '#include "rutis-python.inc"\n\n/* Handle objects that may have resurrected')])

if __name__=='__main__':
    p=argparse.ArgumentParser()
    p.add_argument('--node',type=Path)
    p.add_argument('--python',type=Path)
    a=p.parse_args()
    if a.node: node(a.node)
    if a.python: python(a.python)
