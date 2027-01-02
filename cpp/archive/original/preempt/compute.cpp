#include <atomic>
#include <cstdint>

// This translation unit is compiled without a single scheduler poll.
// Maintain a checksum whose value the caller can independently verify.
extern "C" uint64_t crunch(std::atomic_bool* stop, uint64_t* count) {
    uint64_t n=0,x=11;
    while (!stop->load(std::memory_order_relaxed)) {
        x=x*1664525+1013904223;
        ++n;
    }
    *count=n;
    return x;
}
