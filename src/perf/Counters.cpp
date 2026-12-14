#include "perf/Counters.h"

#ifdef TWILL_PERF_COUNTERS

namespace twill::perf {
namespace {
uint64_t g_counts[kCounterCount];
}

void add(Counter counter, uint64_t n) { g_counts[counter] += n; }

uint64_t read(Counter counter) { return g_counts[counter]; }

void reset() {
  for (uint64_t& count : g_counts) count = 0;
}

}  // namespace twill::perf

#endif
