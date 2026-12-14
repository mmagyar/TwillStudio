#include "perf/RenderTrace.h"

#include <algorithm>
#include <charconv>
#include <map>
#include <set>
#include <sstream>

namespace twill::perf {
namespace {

constexpr size_t kMaxTraceEvents = 4096;
constexpr size_t kMaxTraceLines = 8192;
constexpr size_t kMaxTraceScenarios = 4096;

template <typename T>
bool parse_number(const std::string& text, T& value) {
  const char* begin = text.data();
  const char* end = begin + text.size();
  const auto result = std::from_chars(begin, end, value);
  return result.ec == std::errc() && result.ptr == end;
}

bool validate_scenario(const TraceScenario& scenario, std::string& error) {
  if (scenario.name.empty()) {
    error = "a scenario has no name";
    return false;
  }
  if (scenario.workers == 0) {
    error = "scenario " + scenario.name + " has no workers";
    return false;
  }
  std::map<uint64_t, TraceEvent> blocks;
  std::map<uint64_t, std::vector<const TraceEvent*>> stages;
  std::map<uint16_t, std::vector<const TraceEvent*>> workers;
  uint64_t elapsed = 0;
  for (const TraceEvent& event : scenario.events) {
    if (event.end < event.begin) {
      error = "scenario " + scenario.name + " has an interval ending before it starts";
      return false;
    }
    elapsed = std::max(elapsed, event.end);
    if (event.kind == TraceKind::Block) {
      if (!blocks.emplace(event.block, event).second) {
        error = "scenario " + scenario.name + " has a duplicate block";
        return false;
      }
    } else if (event.kind == TraceKind::Stage) {
      stages[event.block].push_back(&event);
    } else {
      if (event.worker >= scenario.workers) {
        error = "scenario " + scenario.name + " names an unknown worker";
        return false;
      }
      workers[event.worker].push_back(&event);
    }
  }
  if (elapsed == 0) {
    error = "scenario " + scenario.name + " has no elapsed ticks";
    return false;
  }
  for (uint64_t block = 0; block < blocks.size(); ++block) {
    if (!blocks.count(block)) {
      error = "scenario " + scenario.name + " has a gap in its block ids";
      return false;
    }
  }
  for (const auto& entry : blocks) {
    const TraceEvent& block = entry.second;
    auto found = stages.find(entry.first);
    if (found == stages.end()) {
      if (block.begin != block.end) {
        error = "scenario " + scenario.name + " leaves a block without stages";
        return false;
      }
      continue;
    }
    auto& block_stages = found->second;
    std::sort(block_stages.begin(), block_stages.end(), [](const TraceEvent* a, const TraceEvent* b) {
      return a->begin < b->begin || (a->begin == b->begin && a->end < b->end);
    });
    uint64_t cursor = block.begin;
    for (const TraceEvent* stage : block_stages) {
      if (stage->begin != cursor) {
        error = "scenario " + scenario.name + " has a gap in its stages";
        return false;
      }
      cursor = stage->end;
    }
    if (cursor != block.end) {
      error = "scenario " + scenario.name + " has stages that do not cover a block";
      return false;
    }
  }
  for (const auto& entry : stages)
    if (!blocks.count(entry.first)) {
      error = "scenario " + scenario.name + " has a stage for an unknown block";
      return false;
    }
  for (uint32_t worker = 0; worker < scenario.workers; ++worker) {
    auto found = workers.find(uint16_t(worker));
    if (found == workers.end()) {
      error = "scenario " + scenario.name + " leaves a worker without intervals";
      return false;
    }
    auto& intervals = found->second;
    std::sort(intervals.begin(), intervals.end(), [](const TraceEvent* a, const TraceEvent* b) {
      return a->begin < b->begin || (a->begin == b->begin && a->end < b->end);
    });
    uint64_t cursor = 0;
    for (const TraceEvent* interval : intervals) {
      if (interval->begin != cursor) {
        error = "scenario " + scenario.name + " has a worker interval gap";
        return false;
      }
      cursor = interval->end;
    }
    if (cursor != elapsed) {
      error = "scenario " + scenario.name + " does not account for every worker tick";
      return false;
    }
  }
  return true;
}

uint64_t nearest_rank(const std::vector<uint64_t>& sorted, uint32_t percent) {
  if (sorted.empty()) return 0;
  const uint64_t index = (uint64_t(sorted.size()) * percent + 99) / 100;
  return sorted[size_t(std::max<uint64_t>(1, std::min<uint64_t>(index, sorted.size()))) - 1];
}

}

const char* stage_name(TraceStage stage) {
  switch (stage) {
    case TraceStage::Setup: return "setup";
    case TraceStage::Schedule: return "schedule";
    case TraceStage::Dispatch: return "dispatch";
    case TraceStage::Mix: return "mix";
    case TraceStage::Effects: return "effects";
    case TraceStage::Master: return "master";
  }
  return "unknown";
}

bool parse_stage(const std::string& name, TraceStage& stage) {
  for (int i = 0; i < 6; ++i) {
    const auto candidate = static_cast<TraceStage>(i);
    if (name == stage_name(candidate)) {
      stage = candidate;
      return true;
    }
  }
  return false;
}

bool parse_trace_tape(const std::string& text, TraceTape& tape, std::string& error) {
  tape = TraceTape{};
  size_t event_count = 0;
  size_t line_number = 0;
  size_t start = 0;
  std::set<std::string> scenario_names;
  while (start < text.size()) {
    size_t end = text.find('\n', start);
    if (end == std::string::npos) end = text.size();
    std::string line = text.substr(start, end - start);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    start = end + 1;
    ++line_number;
    if (line_number > kMaxTraceLines) {
      error = "the tape has more than " + std::to_string(kMaxTraceLines) + " lines";
      return false;
    }
    std::istringstream input(line);
    std::string key;
    input >> key;
    if (key.empty() || key[0] == '#' || key == "summary" || key == "stage-ticks") continue;
    if (key == "budget") {
      uint64_t budget = 0;
      std::string extra;
      if (!(input >> budget) || budget == 0 || (input >> extra)) {
        error = "line " + std::to_string(line_number) + ": bad budget";
        return false;
      }
      if (tape.budget != 0) {
        error = "line " + std::to_string(line_number) + ": duplicate budget";
        return false;
      }
      tape.budget = budget;
    } else if (key == "scenario") {
      std::string name, workers_text, extra;
      uint32_t workers = 0;
      if (!(input >> name >> workers_text)) {
        error = "line " + std::to_string(line_number) + ": bad scenario";
        return false;
      }
      if (workers_text.rfind("workers=", 0) == 0) {
        if (!parse_number(workers_text.substr(8), workers)) workers = 0;
      } else if (workers_text != "workers" || !(input >> workers)) {
        workers = 0;
      }
      if (tape.budget == 0 || workers == 0 || (input >> extra)) {
        error = "line " + std::to_string(line_number) + ": bad scenario";
        return false;
      }
      if (tape.scenarios.size() >= kMaxTraceScenarios) {
        error = "the tape has more than " + std::to_string(kMaxTraceScenarios) + " scenarios";
        return false;
      }
      if (!scenario_names.insert(name).second) {
        error = "line " + std::to_string(line_number) + ": duplicate scenario";
        return false;
      }
      TraceScenario scenario;
      scenario.name = name;
      scenario.workers = workers;
      scenario.budget = tape.budget;
      tape.scenarios.push_back(scenario);
    } else if (key == "block") {
      uint64_t block = 0;
      uint64_t begin = 0, end = 0;
      std::string extra;
      if (tape.scenarios.empty() || !(input >> block >> begin >> end) || (input >> extra)) {
        error = "line " + std::to_string(line_number) + ": bad block";
        return false;
      }
      tape.scenarios.back().events.push_back(TraceEvent{TraceKind::Block, TraceStage::Setup, block, 0, begin, end});
      ++event_count;
    } else if (key == "stage") {
      uint64_t block = 0;
      std::string name;
      uint64_t begin = 0, end = 0;
      std::string extra;
      TraceStage stage = TraceStage::Setup;
      if (tape.scenarios.empty() || !(input >> block >> name >> begin >> end) || (input >> extra) ||
          !parse_stage(name, stage)) {
        error = "line " + std::to_string(line_number) + ": bad stage";
        return false;
      }
      tape.scenarios.back().events.push_back(TraceEvent{TraceKind::Stage, stage, block, 0, begin, end});
      ++event_count;
    } else if (key == "worker") {
      uint32_t worker = 0;
      std::string kind;
      uint64_t begin = 0, end = 0;
      std::string extra;
      if (tape.scenarios.empty() || !(input >> worker >> kind >> begin >> end) || (input >> extra)) {
        error = "line " + std::to_string(line_number) + ": bad worker interval";
        return false;
      }
      TraceKind trace_kind = TraceKind::WorkerBusy;
      if (kind == "wait") trace_kind = TraceKind::WorkerWait;
      else if (kind != "busy") {
        error = "line " + std::to_string(line_number) + ": unknown worker interval";
        return false;
      }
      if (worker > UINT16_MAX) {
        error = "line " + std::to_string(line_number) + ": worker index is too large";
        return false;
      }
      tape.scenarios.back().events.push_back(
          TraceEvent{trace_kind, TraceStage::Setup, 0, uint16_t(worker), begin, end});
      ++event_count;
    } else {
      error = "line " + std::to_string(line_number) + ": unknown tape key";
      return false;
    }
    if (event_count > kMaxTraceEvents) {
      error = "the tape has more than " + std::to_string(kMaxTraceEvents) + " events";
      return false;
    }
  }
  if (tape.budget == 0 || tape.scenarios.empty()) {
    error = "the tape has no budget or scenarios";
    return false;
  }
  for (const TraceScenario& scenario : tape.scenarios)
    if (!validate_scenario(scenario, error)) return false;
  return true;
}

ScenarioSummary summarize(const TraceScenario& scenario) {
  ScenarioSummary summary;
  std::vector<uint64_t> durations;
  uint64_t elapsed = 0;
  for (const TraceEvent& event : scenario.events) {
    elapsed = std::max(elapsed, event.end);
    summary.events++;
    if (event.kind == TraceKind::Block) {
      ++summary.blocks;
      durations.push_back(event.end - event.begin);
    } else if (event.kind == TraceKind::Stage) {
      summary.stage_ticks[int(event.stage)] += event.end - event.begin;
    } else if (event.kind == TraceKind::WorkerBusy) {
      summary.busy += event.end - event.begin;
    } else if (event.kind == TraceKind::WorkerWait) {
      summary.wait += event.end - event.begin;
    }
  }
  summary.elapsed = elapsed;
  const uint64_t capacity = uint64_t(scenario.workers) * elapsed;
  summary.idle = capacity > summary.busy ? capacity - summary.busy : 0;
  for (uint64_t duration : durations) {
    if (duration > scenario.budget) {
      ++summary.misses;
      summary.excess += duration - scenario.budget;
    }
  }
  std::sort(durations.begin(), durations.end());
  summary.median = nearest_rank(durations, 50);
  summary.p95 = nearest_rank(durations, 95);
  summary.p99 = nearest_rank(durations, 99);
  summary.max = durations.empty() ? 0 : durations.back();
  return summary;
}

std::string format_trace(const TraceTape& tape) {
  std::string out = "budget " + std::to_string(tape.budget) + "\n";
  for (const TraceScenario& scenario : tape.scenarios) {
    out += "scenario " + scenario.name + " workers=" + std::to_string(scenario.workers) + "\n";
    for (const TraceEvent& event : scenario.events) {
      if (event.kind == TraceKind::Block) {
        out += "block " + std::to_string(event.block) + " " + std::to_string(event.begin) + " " +
               std::to_string(event.end) + "\n";
      } else if (event.kind == TraceKind::Stage) {
        out += "stage " + std::to_string(event.block) + " " + stage_name(event.stage) + " " +
               std::to_string(event.begin) + " " + std::to_string(event.end) + "\n";
      } else {
        out += "worker " + std::to_string(event.worker) + " " +
               (event.kind == TraceKind::WorkerBusy ? "busy" : "wait") + " " + std::to_string(event.begin) + " " +
               std::to_string(event.end) + "\n";
      }
    }
    const ScenarioSummary summary = summarize(scenario);
    out += "summary " + scenario.name + " blocks=" + std::to_string(summary.blocks) +
           " misses=" + std::to_string(summary.misses) + " excess=" + std::to_string(summary.excess) +
           " elapsed=" + std::to_string(summary.elapsed) + " busy=" + std::to_string(summary.busy) +
           " wait=" + std::to_string(summary.wait) + " idle=" + std::to_string(summary.idle) +
           " median=" + std::to_string(summary.median) + " p95=" + std::to_string(summary.p95) +
           " p99=" + std::to_string(summary.p99) + " max=" + std::to_string(summary.max) +
           " events=" + std::to_string(summary.events) + "\n";
    out += "stage-ticks " + scenario.name;
    for (int stage = 0; stage < 6; ++stage)
      out += " " + std::string(stage_name(static_cast<TraceStage>(stage))) + "=" +
             std::to_string(summary.stage_ticks[stage]);
    out += "\n";
  }
  return out;
}

}
