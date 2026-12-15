#include "engine/Dispatch.h"

#include <algorithm>
#include <limits>

namespace twill::dispatch {
namespace {

constexpr bool kSubdivisionEnabled = false;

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

SubdivisionBatchResult schedule_serial(const SubdivisionJob* jobs, int job_count, int lanes,
                                       const std::vector<int>& voice_ids) {
  SubdivisionBatchResult out;
  int64_t time = 0;
  for (int i = 0; i < job_count; ++i) out.useful += jobs[i].cost;
  if (lanes == 1) {
    for (int i = 0; i < job_count; ++i) {
      const SubdivisionJob& job = jobs[i];
      out.ledger.push_back(SubjobLedgerEntry{i, job.kind, 0, 0, job.blocks, job.cost, time, time + job.cost});
      time += job.cost;
    }
  } else {
    std::vector<int> costs;
    costs.reserve(voice_ids.size());
    for (int id : voice_ids) costs.push_back(jobs[id].cost);
    std::vector<int> order(voice_ids.size());
    order_tasks(costs.data(), int(costs.size()), order.data());
    for (int slot : order) {
      const int id = voice_ids[size_t(slot)];
      const SubdivisionJob& job = jobs[id];
      out.ledger.push_back(SubjobLedgerEntry{id, job.kind, 0, 0, job.blocks, job.cost, time, time + job.cost});
      time += job.cost;
    }
    for (int i = 0; i < job_count; ++i) {
      if (jobs[i].kind != WorkKind::Mix) continue;
      const SubdivisionJob& job = jobs[i];
      out.ledger.push_back(SubjobLedgerEntry{i, job.kind, 0, 0, job.blocks, job.cost, time, time + job.cost});
      time += job.cost;
    }
  }
  out.ticks = time;
  out.idle = int64_t(lanes) * out.ticks - out.useful;
  return out;
}

SubdivisionBatchResult schedule_merged(const SubdivisionJob* jobs, int job_count, int lanes,
                                       const std::vector<int>& voice_ids, int mix_id) {
  std::vector<int> costs;
  costs.reserve(voice_ids.size());
  for (int id : voice_ids) costs.push_back(jobs[id].cost);
  const int voice_count = int(voice_ids.size());
  const int64_t voice_total = total_cost(costs.data(), voice_count);
  if (lanes <= 1 || voice_count <= 1 || voice_total <= kProductionPolicy.serial_work_limit)
    return schedule_serial(jobs, job_count, lanes, voice_ids);
  std::vector<int> order(voice_ids.size());
  order_tasks(costs.data(), voice_count, order.data());
  std::vector<int> ordered_costs(voice_ids.size());
  std::vector<int> ordered_ids(voice_ids.size());
  for (int i = 0; i < voice_count; ++i) {
    ordered_costs[size_t(i)] = costs[size_t(order[size_t(i)])];
    ordered_ids[size_t(i)] = voice_ids[size_t(order[size_t(i)])];
  }
  const int64_t release = kSyncTickCost;
  std::vector<int64_t> free(size_t(lanes), release);
  SubdivisionBatchResult out;
  for (int i = 0; i < job_count; ++i) out.useful += jobs[i].cost;
  out.wake_notifications = 1;
  int next = 0;
  while (next < voice_count) {
    int64_t now = std::numeric_limits<int64_t>::max();
    for (int lane = 0; lane < lanes; ++lane) now = std::min(now, free[size_t(lane)]);
    bool changed = false;
    for (int lane = 0; lane < lanes; ++lane) {
      if (free[size_t(lane)] != now) continue;
      if (next >= voice_count) break;
      ++out.claim_attempts;
      if (changed) {
        free[size_t(lane)] = now + kClaimTickCost;
        continue;
      }
      const int group = std::min(claim_group_size(ordered_costs.data(), voice_count, next, lanes,
                                                  kProductionPolicy.grouping),
                                 voice_count - next);
      int64_t t = now + kClaimTickCost;
      for (int j = 0; j < group; ++j) {
        const int slot = next + j;
        const int id = ordered_ids[size_t(slot)];
        const int cost = ordered_costs[size_t(slot)];
        const SubdivisionJob& job = jobs[id];
        out.ledger.push_back(SubjobLedgerEntry{id, job.kind, lane, 0, job.blocks, cost, t, t + cost});
        t += cost;
      }
      t += kSyncTickCost;
      free[size_t(lane)] = t;
      ++out.completion_publications;
      next += group;
      changed = true;
    }
  }
  int64_t render_end = release;
  for (int lane = 0; lane < lanes; ++lane) render_end = std::max(render_end, free[size_t(lane)]);
  const int64_t barrier_end = render_end + kSyncTickCost;
  out.barrier_arrivals = lanes;
  int64_t mix_total = 0;
  for (int i = 0; i < job_count; ++i)
    if (jobs[i].kind == WorkKind::Mix) mix_total += jobs[i].cost;
  if (mix_id >= 0 && mix_total > 0) {
    int64_t t = barrier_end;
    for (int i = 0; i < job_count; ++i) {
      if (jobs[i].kind != WorkKind::Mix) continue;
      const SubdivisionJob& job = jobs[i];
      out.ledger.push_back(SubjobLedgerEntry{i, job.kind, 0, 0, job.blocks, job.cost, t, t + job.cost});
      t += job.cost;
    }
  }
  out.ticks = barrier_end + mix_total;
  out.sync = out.claim_attempts + out.completion_publications + out.barrier_arrivals + out.wake_notifications;
  out.idle = int64_t(lanes) * out.ticks - out.useful;
  std::sort(out.ledger.begin(), out.ledger.end(), [](const SubjobLedgerEntry& a, const SubjobLedgerEntry& b) {
    if (a.kind != b.kind) return a.kind < b.kind;
    if (a.job != b.job) return a.job < b.job;
    return a.start < b.start;
  });
  return out;
}

SubdivisionBatchResult schedule_subdivision(const SubdivisionJob* jobs, int job_count, int lanes,
                                            const std::vector<int>& voice_ids, int mix_id) {
  std::vector<int> costs;
  costs.reserve(voice_ids.size());
  for (int id : voice_ids) costs.push_back(jobs[id].cost);
  const int voice_count = int(voice_ids.size());
  const int64_t voice_total = total_cost(costs.data(), voice_count);
  if (lanes <= 1 || voice_count <= 1 || voice_total <= kProductionPolicy.serial_work_limit)
    return schedule_serial(jobs, job_count, lanes, voice_ids);
  const SubdivisionJob* mix_job = mix_id >= 0 ? &jobs[mix_id] : nullptr;
  const int mix_tiles = mix_job && mix_job->kind == WorkKind::Mix ? mix_tile_count(mix_job->blocks, lanes) : 0;
  SubdivisionBatchResult out;
  for (int i = 0; i < job_count; ++i) out.useful += jobs[i].cost;
  out.wake_notifications = 1;
  const int64_t planner = (mix_tiles > 1 ? int64_t(mix_tiles - 1) * kSplitTickCost + kMergeTickCost : 0) +
                          int64_t(voice_count + mix_tiles) * kClaimTickCost + kSyncTickCost;
  const int64_t release = planner;
  std::vector<int> order(voice_ids.size());
  order_tasks(costs.data(), voice_count, order.data());
  std::vector<int64_t> loads(size_t(lanes), 0);
  std::vector<int64_t> lane_time(size_t(lanes), release);
  for (int slot : order) {
    const int id = voice_ids[size_t(slot)];
    const SubdivisionJob& job = jobs[id];
    const int lane = pick_lpt_lane(loads.data(), lanes);
    const int64_t start = lane_time[size_t(lane)];
    out.ledger.push_back(SubjobLedgerEntry{id, job.kind, lane, 0, job.blocks, job.cost, start, start + job.cost});
    lane_time[size_t(lane)] += job.cost;
    loads[size_t(lane)] += job.cost;
  }
  int64_t phase0_end = release;
  for (int lane = 0; lane < lanes; ++lane) phase0_end = std::max(phase0_end, release + loads[size_t(lane)]);
  const int64_t barrier0_end = phase0_end + kSyncTickCost;
  out.barrier_arrivals += lanes;
  if (mix_job && mix_tiles > 0) {
    std::vector<int> tile_cost(static_cast<size_t>(mix_tiles));
    std::vector<int> tile_start(static_cast<size_t>(mix_tiles));
    std::vector<int> tile_blocks(static_cast<size_t>(mix_tiles));
    const int base = mix_job->blocks / mix_tiles;
    const int extra = mix_job->blocks % mix_tiles;
    int block = 0;
    for (int tile = 0; tile < mix_tiles; ++tile) {
      tile_start[size_t(tile)] = block;
      tile_blocks[size_t(tile)] = base + (tile < extra ? 1 : 0);
      tile_cost[size_t(tile)] = tile_blocks[size_t(tile)] * mix_job->voices * kMixVoiceBlockTickCost;
      block += tile_blocks[size_t(tile)];
    }
    std::vector<int> mix_order(static_cast<size_t>(mix_tiles));
    order_tasks(tile_cost.data(), mix_tiles, mix_order.data());
    std::fill(loads.begin(), loads.end(), 0);
    std::fill(lane_time.begin(), lane_time.end(), barrier0_end);
    for (int slot : mix_order) {
      const int tile = mix_order[size_t(slot)];
      const int lane = pick_lpt_lane(loads.data(), lanes);
      const int64_t start = lane_time[size_t(lane)];
      const int cost = tile_cost[size_t(tile)];
      out.ledger.push_back(SubjobLedgerEntry{mix_id, WorkKind::Mix, lane, tile_start[size_t(tile)],
                                             tile_blocks[size_t(tile)], cost, start, start + cost});
      lane_time[size_t(lane)] += cost;
      loads[size_t(lane)] += cost;
    }
    int64_t phase1_end = barrier0_end;
    for (int lane = 0; lane < lanes; ++lane) phase1_end = std::max(phase1_end, barrier0_end + loads[size_t(lane)]);
    out.ticks = phase1_end + kSyncTickCost;
    out.barrier_arrivals += lanes;
  } else {
    out.ticks = barrier0_end;
  }
  out.sync = out.claim_attempts + out.completion_publications + out.barrier_arrivals + out.wake_notifications;
  out.idle = int64_t(lanes) * out.ticks - out.useful;
  std::sort(out.ledger.begin(), out.ledger.end(), [](const SubjobLedgerEntry& a, const SubjobLedgerEntry& b) {
    if (a.kind != b.kind) return a.kind < b.kind;
    if (a.job != b.job) return a.job < b.job;
    if (a.block_start != b.block_start) return a.block_start < b.block_start;
    return a.lane < b.lane;
  });
  return out;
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

int pick_lpt_lane(const int64_t* loads, int lanes) {
  int best = 0;
  for (int lane = 1; lane < lanes; ++lane)
    if (loads[lane] < loads[best]) best = lane;
  return best;
}

int mix_tile_count(int blocks, int lanes) {
  if (blocks <= 0 || lanes <= 0) return 0;
  return std::min(blocks, 2 * lanes);
}

int mix_tile_blocks(int blocks, int lanes, int tile) {
  const int tiles = mix_tile_count(blocks, lanes);
  if (tile < 0 || tile >= tiles) return 0;
  const int base = blocks / tiles;
  const int extra = blocks % tiles;
  return base + (tile < extra ? 1 : 0);
}

SubdivisionBatchResult schedule_subdivision_batch(const SubdivisionJob* jobs, int job_count, int lanes,
                                                  ScheduleKind kind) {
  std::vector<int> voice_ids;
  int mix_id = -1;
  for (int i = 0; i < job_count; ++i) {
    if (jobs[i].kind == WorkKind::Voice) voice_ids.push_back(i);
    else if (mix_id < 0) mix_id = i;
  }
  if (lanes < 1) lanes = 1;
  if (kind == ScheduleKind::Merged || !kSubdivisionEnabled)
    return schedule_merged(jobs, job_count, lanes, voice_ids, mix_id);
  return schedule_subdivision(jobs, job_count, lanes, voice_ids, mix_id);
}

}
