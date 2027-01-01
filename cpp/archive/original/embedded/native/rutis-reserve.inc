// A private reservation is not a heap page. No heap pointers except the
// immortal undefined root may be written until V8 has adopted the region.
// Every allocation still passes the normal LO expansion and observer checks.
namespace {
struct RutisReservation {
  Heap* owner;
  VirtualMemory region;
  size_t area,bytes,done=0;
  size_t offset,first,end,bucket_end;
  Address receipt=0;
  bool armed=false;
  bool consumed=false;
  RutisReservation(Heap* heap,size_t length,size_t buckets,size_t prefix)
      : owner(heap), area(FixedArray::SizeFor(static_cast<int>(length))) {
    offset=MemoryChunkLayout::ObjectStartOffsetInMemoryChunk(LO_SPACE);
    bytes=RoundUp(offset+area,MemoryAllocator::GetCommitPageSize());
    first=offset+FixedArray::SizeFor(0);
    end=first+length*kTaggedSize;
    bucket_end=first+(prefix+buckets)*kTaggedSize;
    region=VirtualMemory(heap->memory_allocator()->data_page_allocator(),
        bytes,{},MemoryChunk::GetAlignmentForAllocation(),PageAllocator::kNoAccess);
  }
  bool matches(Heap* heap,size_t size) const {
    return armed && owner==heap && area==size && done==bytes &&
           region.IsReserved();
  }
};
thread_local RutisReservation* rutis_region=nullptr;
thread_local size_t rutis_commit=0,rutis_adopt=0,rutis_drop=0;
}

void RutisCancelReservationReceipt(Heap* heap) {
  if (rutis_region && rutis_region->owner==heap) rutis_region->receipt=0;
}
void RutisDropRegion() {
  if (!rutis_region) return;
  if (!rutis_region->consumed) ++rutis_drop;
  delete rutis_region;
  rutis_region=nullptr;
}
size_t RutisReservationMetric(int i) {
  if (i==5) return std::exchange(rutis_commit,0);
  if (i==6) return std::exchange(rutis_adopt,0);
  if (i==7) return std::exchange(rutis_drop,0);
  return 0;
}

// -1 means use the stock factory. 0 means there is more to prepare.
// Return 1 only on the turn AFTER the final chunk has been initialized.
int RutisCommitRegion(Heap* heap,size_t length,size_t buckets,size_t prefix) {
  if (heap::ShouldZapGarbage()) return -1;
  if (!rutis_region) {
    rutis_region=new(std::nothrow) RutisReservation(heap,length,buckets,prefix);
    if (!rutis_region) return -1;
  }
  auto& r=*rutis_region;
  if (r.owner!=heap || !r.region.IsReserved() ||
      r.area!=size_t(FixedArray::SizeFor(static_cast<int>(length)))) {
    RutisDropRegion();
    return -1;
  }
  if (r.done==r.bytes) {r.armed=true;return 1;}
  size_t count=std::min(size_t(256*KB),r.bytes-r.done);
  Address base=r.region.address();
  if (!r.region.SetPermissions(base+r.done,count,PageAllocator::kReadWrite)) {
    RutisDropRegion();
    return -1;
  }
  size_t lo=std::max(r.done,r.first),hi=std::min(r.done+count,r.end);
  if (lo<r.bucket_end) {
    size_t stop=std::min(hi,r.bucket_end);
    MemsetTagged(reinterpret_cast<Tagged_t*>(base+lo),Smi::FromInt(-1),
                 (stop-lo)/kTaggedSize);
    lo=stop;
  }
  if (lo<hi)
    MemsetTagged(reinterpret_cast<Tagged_t*>(base+lo),
                 ReadOnlyRoots(heap->isolate()).undefined_value(),(hi-lo)/kTaggedSize);
  r.done+=count;
  rutis_commit+=count;
  return 0;
}

// A GC invalidates the receipt. A different table or a pooled allocation
// uses the original factory initialization. The allocation observer may
// have written a filler header, so repair the first cache line unconditionally.
bool RutisAcceptBacking(Address address,size_t length) {
  auto* r=rutis_region;
  if (!r || !r->armed || r->receipt!=address || r->consumed ||
      r->area!=size_t(FixedArray::SizeFor(static_cast<int>(length)))) return false;
  MemsetTagged(reinterpret_cast<Tagged_t*>(address+FixedArray::SizeFor(0)),
               Smi::FromInt(-1),64/kTaggedSize);
  r->consumed=true;
  ++rutis_adopt;
  return true;
}
bool RutisAccepted(Address a) { return rutis_region && rutis_region->consumed && rutis_region->receipt==a; }
