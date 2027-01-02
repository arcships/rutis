// Included from mark-compact.cc. The log is confined to one Rutis owner and
// one incremental major marking epoch. Its entries are NOT handles. Never
// carry them through movement. A JS entry, an unrelated GC or abandonment
// restores the weak slots and returns their work to the collector first.
namespace {
constexpr size_t kRutisParts = 8;
constexpr size_t kRutisBatch = 2048;
struct RutisBatch {
  struct Entry { Address owner, target; };
  RutisBatch* next;
  size_t used;
  Address offset;
  bool cells;
  Entry items[kRutisBatch];
  // Adjacent targets tend to occupy a small number of bitmap spans.
  // Never compare or scan pointers across different page bitmaps.
  using Cell=MarkBit::CellType;
  struct Range { const MutablePage* page; const Cell* first; const Cell* last; };
  static constexpr size_t limit=128;
  Range ranges[limit];
  size_t length;
  Address registry;
  void remember(const MutablePage* page,MarkBit bit,Address fr) {
    if (length>limit) return;
    if (length && fr!=registry) {length=limit+1;return;}
    registry=fr;
    const Cell* ptr=bit.CellAddress();
    if (length && ranges[length-1].page==page) {
      auto& prev=ranges[length-1];
      prev.first=std::min(prev.first,ptr);
      prev.last=std::max(prev.last,ptr);
    } else if (length<limit) ranges[length++]={page,ptr,ptr};
    else ++length;
  }
  bool unchanged() const {
    if (!length || length>limit) return false;
    for (size_t i=0;i<length;++i) {
      auto range=ranges[i];
      Cell any=0;
      for (auto* p=range.first;p<=range.last;++p) any|=*p;
      if (any) return false;
    }
    return true;
  }
  ObjectSlot slot(const Entry& e) const { return ObjectSlot(e.owner + offset); }
};

thread_local bool rutis_large_epoch=false;
struct RutisEpoch {
  Heap* heap = nullptr;
  uint64_t id = 0;
  RutisBatch* lists[kRutisParts]{};
  RutisBatch* cursor = nullptr;
  RutisBatch* spare = nullptr;
  size_t blocks = 0, part = 0, pages = 0;
  bool checking = false, ready = false, permit_gc = false;
  size_t detached = 0, checked = 0, committed = 0, restored = 0, undone = 0;
  uint64_t retry=0;
  size_t retries=0,assists=0;
  size_t rescues[kRutisParts]{}, confirmed[kRutisParts]{}, fast=0;

  // Keep storage separate from the epoch's ownership of its contents.
  // A retired page contains no accessible entries. Free storage on later
  // owner turns rather than walking the system allocator in the safepoint.
  void retire() {
    for (auto& head : lists) {
      while (head) {
        auto* b = head;
        head = b->next;
        b->used = 0;
        b->next = spare;
        spare = b;
      }
    }
    heap = nullptr;
    id = blocks = part = 0;
    cursor = nullptr;
    checking = ready = permit_gc = false;
  }
  size_t trim(size_t n) {
    size_t i=0;
    while (spare && i<n) {
      auto* b=spare;
      spare=b->next;
      delete b;
      --pages;
      ++i;
    }
    return i;
  }
  RutisBatch* acquire(bool cells) {
    // Bounded log. Overflow or allocation failure leaves the suffix for
    // stock final processing, without dropping anything from a worklist.
    if (blocks>=2048) return nullptr;
    RutisBatch* b=spare;
    if (b) spare=b->next;
    else {
      b=new(std::nothrow) RutisBatch;
      if (!b) return nullptr;
      ++pages;
    }
    b->cells=cells;
    b->used=0;
    auto& head=lists[blocks++ % kRutisParts];
    b->next=head;
    head=b;
    return b;
  }
  static void put(WeakObjects::Local* local,bool cells,Address owner) {
    if (cells) local->weak_cells_local.Push(Cast<WeakCell>(Tagged<Object>(owner)));
    else local->js_weak_refs_local.Push(Cast<JSWeakRef>(Tagged<Object>(owner)));
  }
  // Pop complete blocks so a forced GC or nested entry can synchronously
  // restore the untouched suffix without double-enqueuing a single cell.
  bool undo(size_t budget) {
    if (!heap) return false;
    cursor=nullptr;
    ready=checking=permit_gc=false;
    DisallowGarbageCollection no_gc;
    auto* local=heap->mark_compact_collector()->local_weak_objects();
    for (auto& head:lists) while (head) {
      if (!budget) return true;
      --budget;
      auto* b=head;
      head=b->next;
      for (size_t i=0;i<b->used;++i) {
        auto e=b->items[i];
        if (e.target) {
          b->slot(e).Relaxed_Store(Tagged<Object>(e.target));
          ++undone;
        }
        put(local,b->cells,e.owner);
      }
      b->next=spare;
      spare=b;
      --blocks;
    }
    retire();
    return false;
  }
  void cancel() {undo(SIZE_MAX);}
  // Positive marks are stable until the end of this major GC. Remove
  // rescued entries and send all exceptions back to V8 in bounded slices.
  bool verify() {
    while (!cursor && part<kRutisParts) cursor=lists[part++];
    if (!cursor) {ready=true;return false;}
    auto* local=heap->mark_compact_collector()->local_weak_objects();
    auto* b=cursor;
    cursor=b->next;
    size_t keep=0;
    b->length=0;
    b->registry=0;
    for (size_t i=0;i<b->used;++i) {
      auto e=b->items[i];
      if (!e.target) { put(local,b->cells,e.owner); continue; }
      ++checked;
      auto bit=MarkBit::From(heap->isolate(),e.target);
      if (bit.Get<AccessMode::ATOMIC>()) {
        b->slot(e).Relaxed_Store(Tagged<Object>(e.target));
        put(local,b->cells,e.owner);
        ++restored;
      } else {
        Address fr=b->cells ? Cast<WeakCell>(Tagged<Object>(e.owner))
                                ->finalization_registry().ptr() : 0;
        b->remember(MutablePage::FromAddress(heap->isolate(),e.target),bit,fr);
        b->items[keep++]=e;
      }
    }
    b->used=keep;
    return true;
  }
  // Called by V8's parallel clearing jobs only after the actual root and
  // ephemeron fixed point. A newly live referent must be restored AND have
  // its relocation slot recorded before evacuation can start.
  void finish(size_t part_id, std::vector<Tagged<JSFinalizationRegistry>>& dirty) {
    auto* isolate=heap->isolate();
    size_t revived=0;
    for (auto* b=lists[part_id]; b; b=b->next) {
      // After closure a zero mask is an exact negative for every key in
      // this batch. A single newly marked bit forces per-slot restoration.
      if (b->unchanged()) {
        if (b->cells) {
          auto fr=Cast<JSFinalizationRegistry>(Tagged<Object>(b->registry));
          if (dirty.empty() || dirty.back()!=fr) dirty.push_back(fr);
        }
        confirmed[part_id]+=b->used;
        continue;
      }
      for (size_t i=0;i<b->used;++i) {
        const auto& e=b->items[i];
        if (MarkBit::From(isolate,e.target).Get()) {
          auto target=Cast<HeapObject>(Tagged<Object>(e.target));
          b->slot(e).Relaxed_Store(target);
          MarkCompactCollector::RecordSlot(Cast<HeapObject>(Tagged<Object>(e.owner)),
                                           b->slot(e),target);
          ++revived;
        } else if (b->cells) {
          auto fr=Cast<WeakCell>(Tagged<Object>(e.owner))->finalization_registry();
          if (dirty.empty() || dirty.back()!=fr) dirty.push_back(fr);
        }
      }
    }
    rescues[part_id]=revived;
  }
  void publish() {
    rutis_large_epoch=blocks>=32;
    for (size_t i=0;i<kRutisParts;++i) {
      size_t n=0;
      for (auto* b=lists[i];b;b=b->next) n+=b->used;
      committed+=n-rescues[i];
      restored+=rescues[i];
      rescues[i]=0;
      fast+=std::exchange(confirmed[i],0);
    }
    retire();
  }
};

thread_local RutisEpoch rutis_epoch;
thread_local bool (*rutis_stage_step)(MarkCompactCollector*,uint64_t)=nullptr;
}

void RutisBeforeJS(Heap* heap) {
  if (rutis_epoch.heap==heap) rutis_epoch.cancel();
}
void RutisBeforeGC(Heap* heap,bool major) {
  auto& q=rutis_epoch;
  RutisFlushClosure(heap);
  q.retry=0;  // A new collection supersedes this owner's advisory retry.
  if (q.heap!=heap) return;
  // Consume the permit before the prologue. A nested collection must
  // abort even if it is itself a major collection.
  if (!std::exchange(q.permit_gc,false) || !major || !q.ready ||
      !heap->incremental_marking()->IsMajorMarking() ||
      heap->incremental_marking()->current_trace_id()!=q.id) q.cancel();
}
extern "C" __declspec(dllexport) void rutis_v8_cancel_v5() {
  rutis_epoch.cancel();
}
extern "C" __declspec(dllexport) size_t rutis_v8_epoch_v5(int kind) {
  auto& q=rutis_epoch;
  switch(kind) {
    case 0: return std::exchange(q.detached,0);
    case 1: return std::exchange(q.checked,0);
    case 2: return std::exchange(q.committed,0);
    case 3: return std::exchange(q.restored,0);
    case 4: return std::exchange(q.undone,0);
    case 5: return q.pages*sizeof(RutisBatch);
    case 6: return q.trim(8);
    case 7: return std::exchange(q.fast,0);
    case 8: return std::exchange(q.assists,0);
    default: return 0;
  }
}
