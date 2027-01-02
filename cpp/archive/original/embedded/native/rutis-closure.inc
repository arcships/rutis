// One owner and one major trace per thread. A pending ephemeron wave
// lives in V8 worklist segments. Return every unexamined pair to V8
// before collection, cancellation or teardown, without copying entries.
namespace {
using RutisWave=WeakObjects::WeakObjectWorklist<Ephemeron>;
struct RutisClosure {
  Heap* owner=nullptr;
  uint64_t trace=0;
  RutisWave* original=nullptr;
  RutisWave pending;
  size_t rounds=0,steps=0;
  bool marked=false,scanned=false,complete=false;
  void release() {
    if (original) original->Merge(pending);
    original=nullptr;
    owner=nullptr;
    trace=rounds=steps=0;
    marked=scanned=complete=false;
  }
};
thread_local RutisClosure rutis_closure;
thread_local bool (*rutis_next_wave)(MarkCompactCollector*)=nullptr;
thread_local size_t rutis_measures[16]{};
thread_local int64_t rutis_move_times[4]{};
}

void RutisCancelReservationReceipt(Heap*);
void RutisFlushClosure(Heap* heap) {
  RutisCancelReservationReceipt(heap);
  if (rutis_closure.owner==heap) rutis_closure.release();
}

extern "C" __declspec(dllexport) size_t rutis_v8_budget_v7(int i) {
  if (i>=0 && i<16) return std::exchange(rutis_measures[i],0);
  if (i>=16 && i<20) return std::exchange(rutis_move_times[i-16],0);
  return 0;
}
