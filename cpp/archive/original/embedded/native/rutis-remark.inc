    // Observe the real fixed point, including WeakMap and embedder edges.
    // If V8 needs its linear fallback, decline this trial. Restore every
    // deferred root before that fallback or any weak clearing can run.
    if (trial) {
      local_weak_objects()->next_ephemerons_local.Publish();
      bool fixed = MarkTransitiveClosureUntilFixpoint();
      trial->complete = fixed && trial->seen == trial->slots.size();
      for (size_t i = 0; i < trial->slots.size(); ++i) {
        if (!trial->slots[i]) continue;
        Tagged<Object> value = *FullObjectSlot(trial->slots[i]);
        if (!IsHeapObject(value)) {
          trial->complete = false;
          continue;
        }
        auto object = Cast<HeapObject>(value);
        trial->live[i] = !MarkingHelper::ShouldMarkObject(heap_, object) ||
                         marking_state_->IsMarked(object);
      }
      for (Address addr : trial->slots) {
        if (addr) root_visitor.VisitRootPointer(Root::kGlobalHandles, nullptr,
                                                FullObjectSlot(addr));
      }
    }
