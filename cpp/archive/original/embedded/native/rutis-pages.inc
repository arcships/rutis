// Transfer only pre-freed pages after pointer updating. Normal background
// allocation also reads delayed_then_pooled_pages_ under chunks_mutex_.
// Swap its storage at the safepoint and never touch that vector from idle
// code. Each page goes to either the allocator or one retired list.
namespace {
struct RutisRetiredPages {
  MemoryAllocator* allocator;
  std::vector<MutablePage*> release;
  std::vector<NormalPage*> pool;
};
thread_local RutisRetiredPages* rutis_delayed=nullptr;
thread_local bool rutis_defer=false;
thread_local size_t rutis_release_budget=0;
thread_local size_t rutis_released=0;
}
void RutisDeferPages(MemoryAllocator* allocator) {
  rutis_defer=true;
  allocator->ReleaseDelayedPages();
  rutis_defer=false;
}

extern "C" __declspec(dllexport) size_t rutis_v8_release_v5() {
  auto* allocator=Isolate::Current()->heap()->memory_allocator();
  if (!rutis_delayed || rutis_delayed->allocator!=allocator) return 0;
  rutis_release_budget=32;
  rutis_released=0;
  allocator->ReleaseDelayedPages();
  rutis_release_budget=0;
  return rutis_released;
}

void MemoryAllocator::ReleaseDelayedPages() {
  auto* q=rutis_delayed;
  if (q && q->allocator==this) {
    // A later normal GC, pressure or teardown drains any leftover work.
    while (!q->release.empty()) {
      auto* page=q->release.back();
      q->release.pop_back();
      PerformFreeMemory(page);
      if (rutis_release_budget) { ++rutis_released; return; }
    }
    while (!q->pool.empty()) {
      auto* page=q->pool.back();
      q->pool.pop_back();
      memory_pool()->Add(isolate_,page);
      if (rutis_release_budget && ++rutis_released>=rutis_release_budget) return;
    }
    delete q;
    rutis_delayed=nullptr;
    if (rutis_release_budget) return;
  }
  if (rutis_defer && !rutis_delayed) {
    if (auto* pages=new(std::nothrow) RutisRetiredPages) {
      pages->allocator=this;
      pages->release.swap(delayed_then_released_pages_);
      pages->pool.swap(delayed_then_pooled_pages_);
      rutis_delayed=pages;
    }
  }