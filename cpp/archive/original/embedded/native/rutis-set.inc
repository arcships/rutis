// Runs only in the embedding isolate. A weak handle to the old table
// detects replacement, clear and death. Only immediate keys are copied:
// a partially built index cannot make a weak target reachable.
bool RutisPretenureStorage(Heap*);
void RutisDropRegion();
int RutisCommitRegion(Heap*,size_t,size_t,size_t);
bool RutisAccepted(Address);
size_t RutisReservationMetric(int);
namespace {
struct RutisSetPlan {
  Address* source=nullptr;
  Address* dest=nullptr;
  int copied=0, idle=0;
  void reset() {
    RutisDropRegion();
    if (source) GlobalHandles::Destroy(source);
    if (dest) GlobalHandles::Destroy(dest);
    source=dest=nullptr;
    copied=idle=0;
  }
  bool valid(Tagged<OrderedHashSet> table) {
    return !table->IsObsolete() && !table->NumberOfDeletedElements() &&
           table->NumberOfElements()>=copied;
  }
  bool advance(Tagged<OrderedHashSet> from,Tagged<OrderedHashSet> to,int budget) {
    DisallowGarbageCollection no_gc;
    int last=std::min(from->NumberOfElements(),copied+budget);
    int base=OrderedHashSet::HashTableStartIndex();
    int buckets=to->NumberOfBuckets();
    for (;copied<last;++copied) {
      auto key=from->KeyAt(InternalIndex(copied));
      if (!IsSmi(key)) return false;
      int bucket=base+(Smi::ToInt(Object::GetHash(key)) & (buckets-1));
      int idx=base+buckets+copied*OrderedHashSet::kEntrySize;
      to->set(idx,key);
      to->set(idx+1,to->get(bucket));
      to->set(bucket,Smi::FromInt(copied));
    }
    to->set(OrderedHashSet::NumberOfElementsIndex(),Smi::FromInt(copied));
    return true;
  }
};
thread_local RutisSetPlan rutis_plan;
thread_local size_t rutis_published=0, rutis_indexed=0, rutis_fallback=0;
void RutisWatchSet(Isolate* isolate,Tagged<OrderedHashSet> table) {
  auto& p=rutis_plan;
  if (table->Capacity()<16384 || table->Capacity()>524288 ||
      !RutisPretenureStorage(isolate->heap())) return;
  p.reset();
  p.source=isolate->global_handles()->Create(table.ptr()).location();
  GlobalHandles::MakeWeak(&p.source);
}
bool RutisPublishSet(Isolate* isolate,Tagged<JSSet> set,Tagged<OrderedHashSet> table) {
  auto& p=rutis_plan;
  if (!p.source || *p.source!=table.ptr() || !RutisPretenureStorage(isolate->heap()))
    return false;
  if (p.dest && p.valid(table) && table->NumberOfElements()==table->Capacity() &&
      table->NumberOfElements()-p.copied<=2048) {
    auto next=Cast<OrderedHashSet>(Tagged<Object>(*p.dest));
    if (p.advance(table,next,2048)) {
      table->set(OrderedHashSet::NextTableIndex(),next);
      set->set_table(next);
      ++rutis_published;
      p.reset();
      RutisWatchSet(isolate,next);
      return true;
    }
  }
  ++rutis_fallback;
  p.reset();
  return false;
}
}  // namespace

extern "C" __declspec(dllexport) size_t rutis_v8_set_v6(int action) {
  auto& p=rutis_plan;
  if (action>=5) return RutisReservationMetric(action);
  if (action==2) return std::exchange(rutis_published,0);
  if (action==3) return std::exchange(rutis_indexed,0);
  if (action==4) return std::exchange(rutis_fallback,0);
  if (!action || !p.source) {p.reset();return 0;}
  auto* isolate=Isolate::Current();
  if (!RutisPretenureStorage(isolate->heap())) return 0;
  HandleScope scope(isolate);
  auto table=Cast<OrderedHashSet>(Tagged<Object>(*p.source));
  if (!p.valid(table)) {p.reset();return 0;}
  if (table->NumberOfElements()==p.copied) {
    if (++p.idle>64) p.reset();
    return 0;
  }
  p.idle=0;
  if (!p.dest) {
    if (table->NumberOfElements()*4<table->Capacity()*3) return 0;
    if (!IsSmi(table->KeyAt(InternalIndex(0)))) {p.reset();return 0;}
    Handle<OrderedHashSet> dst;
    const int cap=table->Capacity()*2;
    const int buckets=cap/OrderedHashSet::kLoadFactor;
    const int prefix=OrderedHashSet::HashTableStartIndex();
    const int length=prefix+buckets+cap*OrderedHashSet::kEntrySize;
    int status=cap>=65536 ? RutisCommitRegion(isolate->heap(),length,buckets,prefix) : -1;
    if (!status) return 0;
    if (status>0) {
      // The special factory receipt is valid for exactly this allocation.
      auto backing=isolate->factory()->NewFixedArrayWithMap(
          OrderedHashSet::GetMap(isolate->roots_table()),length,AllocationType::kOld);
      dst=Cast<OrderedHashSet>(backing);
      if (!RutisAccepted(dst->address())) {
        for (int i=0;i<buckets;++i) dst->set(prefix+i,Smi::FromInt(-1));
      }
      dst->set(OrderedHashSet::NumberOfBucketsIndex(),Smi::FromInt(buckets));
      dst->set(OrderedHashSet::NumberOfElementsIndex(),Smi::zero());
      dst->set(OrderedHashSet::NumberOfDeletedElementsIndex(),Smi::zero());
      RutisDropRegion();
    } else if (!OrderedHashSet::Allocate(isolate,cap,AllocationType::kOld).ToHandle(&dst)) {
      p.reset();
      return 0;
    }
    // Allocation may collect or move the weak source.
    if (!p.source) return 0;
    table=Cast<OrderedHashSet>(Tagged<Object>(*p.source));
    if (!p.valid(table)) {p.reset();return 0;}
    p.dest=isolate->global_handles()->Create(dst->ptr()).location();
  }
  int before=p.copied;
  if (!p.advance(table,Cast<OrderedHashSet>(Tagged<Object>(*p.dest)),2048)) {
    ++rutis_fallback;
    p.reset();
    return 0;
  }
  rutis_indexed+=p.copied-before;
  return p.copied-before;
}
