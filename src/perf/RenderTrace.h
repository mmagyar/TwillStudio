#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace twill::perf {

enum class TraceStage : uint8_t { Setup, Schedule, Dispatch, Mix, Effects, Master };
enum class TraceKind : uint8_t { Block, Stage, WorkerBusy, WorkerWait };

struct TraceEvent {
  TraceKind kind = TraceKind::Stage;
  TraceStage stage = TraceStage::Setup;
  uint64_t block = 0;
  uint16_t worker = 0;
  uint64_t begin = 0;
  uint64_t end = 0;
};

struct TraceScenario {
  std::string name;
  uint32_t workers = 0;
  uint64_t budget = 0;
  std::vector<TraceEvent> events;
};

struct TraceTape {
  uint64_t budget = 0;
  std::vector<TraceScenario> scenarios;
};

struct ScenarioSummary {
  uint32_t blocks = 0;
  uint32_t misses = 0;
  uint64_t excess = 0;
  uint64_t elapsed = 0;
  uint64_t busy = 0;
  uint64_t wait = 0;
  uint64_t idle = 0;
  uint64_t median = 0;
  uint64_t p95 = 0;
  uint64_t p99 = 0;
  uint64_t max = 0;
  uint64_t events = 0;
  uint64_t stage_ticks[6] = {};
};

class TraceRecorder {
 public:
  explicit TraceRecorder(size_t capacity) : events_(capacity) {}

  bool record(const TraceEvent& event) {
    const size_t index = count_.load(std::memory_order_relaxed);
    if (index >= events_.size()) {
      lost_.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    events_[index] = event;
    count_.store(index + 1, std::memory_order_release);
    return true;
  }

  size_t size() const {
    const size_t count = count_.load(std::memory_order_acquire);
    return count < events_.size() ? count : events_.size();
  }

  uint64_t lost() const { return lost_.load(std::memory_order_relaxed); }

  const TraceEvent* data() const { return events_.data(); }

  void clear() {
    count_.store(0, std::memory_order_relaxed);
    lost_.store(0, std::memory_order_relaxed);
  }

 private:
  std::vector<TraceEvent> events_;
  std::atomic<size_t> count_{0};
  std::atomic<uint64_t> lost_{0};
};

bool parse_trace_tape(const std::string& text, TraceTape& tape, std::string& error);
std::string format_trace(const TraceTape& tape);
ScenarioSummary summarize(const TraceScenario& scenario);
const char* stage_name(TraceStage stage);
bool parse_stage(const std::string& name, TraceStage& stage);

}  // namespace twill::perf
