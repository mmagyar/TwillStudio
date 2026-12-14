#include "engine/Dispatch.h"

#include <algorithm>

namespace twill::dispatch {
namespace {

int macro_weight(int engine) {
  switch (engine) {
    case 19: return 9;
    case 6: return 7;
    case 13: return 6;
    case 8: return 3;
    case 11: return 2;
    default: return 2;
  }
}

}

int estimated_voice_cost(bool sampler, int macro_engine, int batch_size) {
  const int weight = sampler ? 1 : macro_weight(macro_engine);
  return std::max(1, weight * std::max(1, batch_size));
}

void order_tasks(const int* costs, int count, int* order) {
  for (int i = 0; i < count; ++i) {
    const int value = i;
    int at = i;
    while (at > 0 && costs[order[at - 1]] < costs[value]) {
      order[at] = order[at - 1];
      --at;
    }
    order[at] = value;
  }
}

int64_t total_cost(const int* costs, int count) {
  int64_t total = 0;
  for (int i = 0; i < count; ++i) total += costs[i];
  return total;
}

int claim_group_size(const int* ordered_costs, int count, int next, int lanes, Grouping grouping) {
  if (next >= count || count <= 0) return 0;
  if (grouping == Grouping::One || lanes <= 1) return 1;
  const int remaining_count = count - next;
  const int64_t remaining = total_cost(ordered_costs + next, remaining_count);
  const int64_t budget = (remaining + lanes - 1) / lanes;
  const int max_group = (remaining_count + lanes - 1) / lanes;
  int group = 0;
  int64_t taken = 0;
  while (group < max_group && next + group < count &&
         taken + ordered_costs[next + group] <= budget) {
    taken += ordered_costs[next + group];
    ++group;
  }
  return group > 0 ? group : 1;
}

bool use_serial_path(int task_count, int64_t total, int lanes, const Policy& policy) {
  if (task_count <= 1 || lanes <= 1) return true;
  return policy.serial_work_limit > 0 && total <= policy.serial_work_limit;
}

}
