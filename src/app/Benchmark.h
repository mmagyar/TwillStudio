#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include "platform/Platform.h"

namespace twill {

class App;
class Canvas;

struct Calibration {
  static constexpr int max_level = 8;
  int level = 1;
  bool confirming = false;

  bool exhausted() const { return level > max_level; }
  bool record(unsigned late) {
    if (!late) {
      ++level;
      confirming = false;
    } else if (confirming) {
      return true;
    } else {
      confirming = true;
    }
    return false;
  }
};

class Benchmark {
 public:
  explicit Benchmark(App& owner);
  void menu();
  bool active() const { return bool(editor_); }
#ifdef TWILL_VITA_DEV
  App& editor() { return *editor_; }
#endif
  void frame(Canvas& canvas, bool cancel);
  void request_stop() { cancel_ = true; }
  void interrupt();

 private:
  enum class Run { Offline, Live, Both, Calibrate };
  void start(Run run);
  void begin_pass();
  void prepare_editor(int level);
  void render(float* out, int frames);
  void finish_pass(const char* interruption = nullptr);
  void finish(std::string result);
  bool save(const std::string& tail);
  void load_level();

  App& owner_;
  Platform& platform_;
  std::unique_ptr<App> editor_;
  Run run_ = Run::Offline;
  Calibration calibration_;
  int preset_ = 0, level_ = 1;
  bool safe_, live_ = false;
  AudioInfo audio_;
  bool cancel_ = false;
  static constexpr int passage = 393216;
  static constexpr int action_interval = 12288;
  uint64_t applied_revision_[passage / action_interval]{};
  std::atomic<int> rendered_{0};
  std::atomic<bool> stop_{false};
  std::thread worker_;
  uint64_t elapsed_us_ = 0, started_us_ = 0;
  int actions_ = 0, cpu_mhz_ = 0, return_row_ = 0;
  std::string path_, report_, summary_;
};

}
