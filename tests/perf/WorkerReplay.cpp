#include "Measurement.h"
#include "engine/Engine.h"
#include "engine/Snapshot.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <ucontext.h>

namespace twill {

struct TestPlugin final : PluginInstance {
  int calls = 0;
  void process(const PluginEvent*, int, float* left, float* right, int frames) override {
    ++calls;
    std::fill_n(left, frames, 0.25f);
    std::fill_n(right, frames, -0.5f);
  }
  std::string name() const override { return "fixture"; }
  bool save_state(std::vector<uint8_t>&) override { return false; }
  bool load_state(const std::vector<uint8_t>&) override { return false; }
  std::vector<Param> params() override { return {}; }
  std::string param_text(uint32_t, double) override { return {}; }
  void set_param(uint32_t, double) override {}
};

struct WorkerReplay final : Engine::WorkerProbe {
  enum State { Runnable, Claimed, Unregistered, Parking, Parked, Stopped };
  struct Helper {
    ucontext_t context{};
    std::array<char, 256 * 1024> stack{};
    State state = Runnable;
    int empty_checks = 0;
  };
  Engine engine{8};
  Engine serial{8};
  Helper helpers[3];
  ucontext_t scheduler{};
  static inline thread_local WorkerReplay* active;
  int lane = 0;
  int bursts, idle_ticks, tick_us;
  int turns[4];
  int64_t tick = 0;
  int burst = 0;
  int turn = 0;
  bool idle = false;
  bool before_park = false;
  bool before_registration = false;
  bool busy_stop = false;
  bool measuring = false;
  uint64_t notifications = 0, parks = 0, polls = 0, failed = 0, transitions = 0, completed = 0;
  uint64_t idle_failures = 0, first_turn = 0, wake_locks = 0, stranded = 0;
  uint64_t wakes[3] = {};
  std::string trace;
  std::vector<float> audio;

  static void worker() {
    auto& self = *active;
    self.engine.worker_main(nullptr, nullptr, self.lane);
    self.helpers[self.lane].state = Stopped;
  }

  void resume(int id) {
    auto& h = helpers[id];
    if (h.state == Parked || h.state == Stopped) fail("helper %d unavailable at burst %d", id, burst);
    lane = id;
    if (swapcontext(&scheduler, &h.context)) infra("cannot schedule helper");
    lane = 0;
  }

  void suspend(State state) {
    auto& h = helpers[lane];
    h.state = state;
    if (swapcontext(&h.context, &scheduler)) infra("cannot yield helper");
  }

  void park(uint32_t seen) override {
    helpers[lane].empty_checks = 0;
    if (before_park && lane == 1) suspend(Parking);
    if (engine.wake_epoch_.load() != seen) return;
    if (measuring) ++parks;
    suspend(Parked);
  }

  void notify() override {
    if (measuring) {
      if ((engine.job_state_.load() & 0xffffffffu) != (4u << 16)) fail("notification before publication");
      ++notifications;
    }
    for (int id : {1, 2}) {
      auto& h = helpers[id];
      if (h.state != Parked) continue;
      h.state = Runnable;
      if (measuring) {
        ++transitions;
        if (++wakes[id] != uint64_t(burst + 1)) fail("duplicate wake for helper %d", id);
      }
    }
  }

  void empty_queue() override {
    if (!lane) return;
    if (before_registration) suspend(Unregistered);
    if (!measuring) return;
    if (++helpers[lane].empty_checks > 2) clock_us(true);
  }

  int64_t clock_us(bool poll) override {
    if (poll) {
      suspend(Runnable);
      if (measuring) ++polls;
    }
    return tick * tick_us;
  }

  void claim(int first, int count) override {
    if (!count) {
      if (measuring) {
        ++failed;
        if (idle) ++idle_failures;
      }
      return;
    }
    if (!lane || count != 1 || first != turn - 1) fail("unexpected claim %d+%d on lane %d", first, count, lane);
    if (measuring) {
      if (first == 0) first_turn = std::max(first_turn, uint64_t(turn));
      trace += " " + std::to_string(lane) + ":" + std::to_string(first);
    }
    helpers[lane].empty_checks = 0;
    suspend(Claimed);
  }

  void stop() {
    engine.request_worker_stop();
    for (int id : {1, 2}) {
      resume(id);
      if (helpers[id].state != Stopped) fail("unfinished helper %d", id);
    }
    if (engine.sleepers_ || engine.work_waiting() || engine.plugin_task_state_) fail("unfinished shutdown");
    engine.workers_.clear();
  }

  void published() override {
    if ((engine.job_state_.load() & 0xffffffffu) != (4u << 16)) fail("incomplete publication");
    if (measuring) trace += std::to_string(burst);
    for (turn = 1; turn <= 4; ++turn) {
      const int id = turns[turn - 1];
      resume(id);
      if (helpers[id].state != Claimed) fail("missed claim at burst %d turn %d", burst, turn);
      ++tick;
    }
    if (busy_stop) {
      if (engine.job_done_ == 4) fail("no outstanding jobs at stop");
      stop();
    } else {
      for (int id : {1, 2}) resume(id);
    }
    if (measuring) stranded += 4 - engine.job_done_;
    if (engine.job_done_ != 4 || engine.work_waiting()) fail("stranded jobs at burst %d", burst);
    if (measuring) {
      completed += engine.job_done_;
      trace += "\n";
    }
  }

  void span(State first = Parked, State second = Parked) {
    idle = true;
    for (int i = 0; i < idle_ticks; ++i) {
      ++tick;
      for (int id : {1, 2}) {
        const auto state = helpers[id].state;
        if (state == Runnable) resume(id);
      }
      if (!measuring && helpers[1].state == first && helpers[2].state == second) break;
    }
    idle = false;
    if (helpers[1].state != first || helpers[2].state != second)
      fail("helpers did not settle");
  }

  void render() {
    std::array<float, 2 * Engine::kSubBlock> actual{}, expected{};
    serial.render(expected.data(), Engine::kSubBlock);
    engine.render_block(actual.data(), Engine::kSubBlock, 0);
    if (std::memcmp(actual.data(), expected.data(), sizeof actual)) fail("serial audio mismatch at burst %d", burst);
    audio.insert(audio.end(), actual.begin(), actual.end());
  }

  void start() {
    active = this;
    engine.worker_probe_ = this;
    engine.workers_.resize(2);
    for (int id : {1, 2}) {
      auto& h = helpers[id];
      if (getcontext(&h.context)) infra("cannot initialize helper");
      h.context.uc_stack.ss_sp = h.stack.data();
      h.context.uc_stack.ss_size = h.stack.size();
      h.context.uc_link = &scheduler;
      makecontext(&h.context, worker, 0);
      resume(id);
      if (h.state != Parked) fail("helper did not start asleep");
    }
  }

  void run(const char* tape) {
    std::ifstream input(tape);
    int notes[4];
    input >> bursts >> idle_ticks >> tick_us;
    for (int& note : notes) input >> note;
    for (int& id : turns) input >> id;
    if (!input || bursts != 100 || idle_ticks != 1000 || tick_us != 1 ||
        !std::all_of(turns, turns + 4, [](int id) { return id == 1 || id == 2; })) fail("invalid worker tape");
    Project project;
    project.tracks.emplace_back();
    auto& track = project.tracks.front();
    track.voices = 4;
    track.macro.engine = 8;
    auto& clip = project.add_clip(0, kTicksPerQuarter);
    for (int pitch : notes) {
      Note note;
      note.id = clip.next_note_id++;
      note.pitch = pitch;
      note.length = clip.length;
      clip.notes.push_back(note);
    }
    track.arrangement.push_back({0, clip.id, 0, clip.length});
    for (Engine* e : {&engine, &serial}) {
      e->submit(build_snapshot(project, 8, 1));
      e->play();
    }
    start();
    engine.in_callback_.store(true);
    measuring = true;
    for (; burst < bursts; ++burst) {
      render();
      if (burst + 1 < bursts) span();
    }
    measuring = false;
    span();
    if (completed != 400 || idle_failures || first_turn != 1 ||
        std::none_of(audio.begin(), audio.end(), [](float v) { return v != 0; })) fail("incomplete worker replay");
    TestPlugin plugin;
    engine.plugin_[0].inst = &plugin;
    engine.run_plugins();
    engine.finish_plugin_task();
    if (plugin.calls != 1 || engine.plugin_task_state_ || engine.plugin_task_[0].out[0][0] != 0.25f)
      fail("plugin fallback missed");
    engine.plugin_[0].inst = nullptr;
    trace += "plugin fallback\n";
    before_park = true;
    for (int id : {1, 2}) resume(id);
    span(Parking, Parked);
    before_park = false;
    before_registration = true;
    render();
    trace += "publication before park\npublication after park\n";
    span(Unregistered, Unregistered);
    if (engine.sleepers_) fail("helpers already registered");
    before_registration = false;
    busy_stop = true;
    render();
    trace += "stop busy\n";
    engine.in_callback_.store(false);
    engine.quit_workers_.store(false);
    for (auto& h : helpers) h.state = Runnable;
    start();
    stop();
    trace += "stop idle\n";
    active = nullptr;
  }
};

}

extern "C" int __real_pthread_mutex_lock(pthread_mutex_t*);
extern "C" int __wrap_pthread_mutex_lock(pthread_mutex_t* mutex) {
  auto* replay = twill::WorkerReplay::active;
  if (replay && replay->measuring) ++replay->wake_locks;
  return __real_pthread_mutex_lock(mutex);
}

int main(int argc, char** argv) {
  if (argc != 8 || std::string(argv[1]) != "worker-waits" ||
      std::string(argv[2]) != "--output" || std::string(argv[4]) != "--tape" ||
      std::string(argv[6]) != "--expected") infra("invalid worker arguments");
  auto replay = std::make_unique<twill::WorkerReplay>();
  auto& r = *replay;
  r.run(argv[5]);
  bool ok = false;
  const auto expected = read_text(argv[7], ok);
  if (!ok || r.trace != expected) fail("unexpected ordered worker output");
  Output out(argv[3]);
  out.text(r.trace);
  out.write(r.audio.data(), r.audio.size() * sizeof(float));
  out.close();
  const std::vector<Count> counts = {
      {"notifications", r.notifications}, {"wake_locks", r.wake_locks}, {"parks", r.parks}, {"idle_polls", r.polls},
      {"failed_claims", r.failed}, {"total", r.notifications + r.wake_locks + r.parks + r.polls + r.failed},
      {"transitions", r.transitions}, {"idle_failed_claims", r.idle_failures}, {"jobs", r.completed},
      {"first_claim_turn", r.first_turn}, {"stranded", r.stranded},
      {"helper_1_wakes", r.wakes[1]}, {"helper_2_wakes", r.wakes[2]}};
  std::vector<Unit> units;
  for (const auto& c : counts) {
    std::string unit = "operations";
    if (c.name == "first_claim_turn") unit = "helper turns";
    if (c.name == "stranded" || c.name == "jobs") unit = "jobs";
    if (c.name == "transitions" || c.name.find("_wakes") != std::string::npos) unit = "wake transitions";
    units.push_back({c.name, unit});
  }
  print_measurement("worker-waits", units, counts, {}, out.bytes);
}
