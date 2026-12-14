#pragma once
#include <cstdint>

namespace twill::dispatch {

enum class Grouping : uint8_t { One, Adaptive };

struct Policy {
  bool cost_aware = true;
  Grouping grouping = Grouping::Adaptive;
  int serial_work_limit = 0;
};

constexpr Policy kProductionPolicy{true, Grouping::Adaptive, 8};
constexpr Policy kReferencePolicy{false, Grouping::One, 0};

void order_tasks(const int* costs, int count, int* order);
int64_t total_cost(const int* costs, int count);
int claim_group_size(const int* ordered_costs, int count, int next, int lanes, Grouping grouping);
bool use_serial_path(int task_count, int64_t total, int lanes, const Policy& policy);
int estimated_voice_cost(bool sampler, int macro_engine, int batch_size);

}
