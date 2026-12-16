#pragma once
#include <cstdint>
#include <vector>

namespace twill::dispatch {

enum class Grouping : uint8_t { One, Adaptive };

struct Policy {
  bool cost_aware = true;
  Grouping grouping = Grouping::Adaptive;
  int serial_work_limit = 0;
};

constexpr Policy kProductionPolicy{true, Grouping::Adaptive, 8};
constexpr Policy kReferencePolicy{false, Grouping::One, 0};

constexpr int kClaimTickCost = 1;
constexpr int kSplitTickCost = 1;
constexpr int kMergeTickCost = 1;
constexpr int kSyncTickCost = 1;
constexpr int kMixVoiceBlockTickCost = 2;

enum class WorkKind : uint8_t { Voice, Mix };
enum class ScheduleKind : uint8_t { Merged, Subdivision };

struct SubdivisionJob {
  WorkKind kind = WorkKind::Voice;
  int cost = 0;
  int blocks = 1;
  int voices = 0;
};

struct SubjobLedgerEntry {
  int job = 0;
  WorkKind kind = WorkKind::Voice;
  int lane = 0;
  int block_start = 0;
  int block_count = 1;
  int cost = 0;
  int64_t start = 0;
  int64_t end = 0;
};

struct SubdivisionBatchResult {
  int64_t ticks = 0;
  int64_t idle = 0;
  int64_t useful = 0;
  int64_t sync = 0;
  int64_t claim_attempts = 0;
  int64_t completion_publications = 0;
  int64_t barrier_arrivals = 0;
  int64_t wake_notifications = 0;
  std::vector<SubjobLedgerEntry> ledger;
};

void order_tasks(const int* costs, int count, int* order);
int64_t total_cost(const int* costs, int count);
int claim_group_size(const int* ordered_costs, int count, int next, int lanes, Grouping grouping);
bool use_serial_path(int task_count, int64_t total, int lanes, const Policy& policy);
int estimated_voice_cost(bool sampler, int macro_engine, int batch_size);

int pick_lpt_lane(const int64_t* loads, int lanes);
int mix_tile_count(int blocks, int lanes);
int mix_tile_blocks(int blocks, int lanes, int tile);
SubdivisionBatchResult schedule_subdivision_batch(const SubdivisionJob* jobs, int job_count, int lanes,
                                                  ScheduleKind kind);

}
