#include "perf/Counters.h"

#ifdef TWILL_PERF_COUNTERS

#include <atomic>

namespace twill::perf {
namespace {
std::atomic<uint64_t> g_counts[kCounterCount];
}

void add(Counter counter, uint64_t n) { g_counts[counter].fetch_add(n, std::memory_order_relaxed); }

uint64_t read(Counter counter) { return g_counts[counter].load(std::memory_order_relaxed); }

void reset() {
  for (std::atomic<uint64_t>& count : g_counts) count.store(0, std::memory_order_relaxed);
}

}  // namespace twill::perf

#endif
