#include "app/Benchmark.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include "Version.h"
#include "app/App.h"
#include "app/ArrangementView.h"
#include "app/BenchmarkProjects.h"
#include "app/PresetLoader.h"
#ifdef TWILL_VITA_DEV
#include "platform/vita/Dev.h"
#endif
#ifdef __vita__
#include <psp2/power.h>
#endif

namespace twill {
namespace {

constexpr int output_rate = Engine::kSampleRate;

void scroll_and_pan(App& app, int step) {
  Gesture g;
  g.kind = Gesture::Wheel;
  g.x = app.content_rect().x + 1;
  g.y = app.content_rect().y + 1;
  g.wheel_x = step % 2 ? -0.5f : 0.5f;
  app.arrangement().pointer(g);
  app.history().set_track_param(0, kParamPan, step % 2 ? -0.25f : 0.25f);
}

struct Preset {
  const char* name;
  const char* version;
  const char* script;
  void (*build)(App&, int);
  void (*act)(App&, int);
};

constexpr Preset presets[] = {
    {"Normal", "normal-v1", "scroll-pan-v2", build_benchmark_project, scroll_and_pan},
    {"Stress", "stress-v1", "scroll-pan-v2", build_benchmark_project, scroll_and_pan},
};

const char* saved_level(bool safe) {
  return safe ? "benchmarks/stress-v1-safe.txt" : "benchmarks/stress-v1-low.txt";
}

std::string count(unsigned value, unsigned total) {
  return std::to_string(value) + "/" + std::to_string(total);
}

}

Benchmark::Benchmark(App& owner) : owner_(owner), platform_(owner.platform()), safe_(owner.safe_audio()) {
  load_level();
}

void Benchmark::load_level() {
  std::vector<uint8_t> data;
  level_ = 1;
  if (platform_.read_file(saved_level(safe_), data) && data.size() == 1 &&
      data[0] > '0' && data[0] <= '0' + Calibration::max_level)
    level_ = data[0] - '0';
}

void Benchmark::menu() {
  std::vector<InspectorField> rows;
  rows.push_back({"Workload", [this] {
    std::string name = presets[preset_].name;
    if (preset_ == 1) name += " " + std::to_string(level_);
    return name;
  }, [this](int step, bool) {
    constexpr int n = sizeof presets / sizeof *presets;
    preset_ = (preset_ + n + step) % n;
  }});
  rows.push_back({"Audio buffer", [this] { return safe_ ? "Safe" : "Low"; },
                  [this](int, bool) { safe_ = !safe_; load_level(); }});
  auto action = [&](const char* label, Run run) {
    rows.push_back({label, [] { return button_labels("press A"); }, nullptr, [this, run] { start(run); }});
  };
  action("Offline render", Run::Offline);
  action("Live playback stress", Run::Live);
  action("Run both", Run::Both);
  action("Calibrate stress", Run::Calibrate);
  owner_.open_inspector("Performance benchmark", std::move(rows), button_labels("B stops a run"));
  owner_.inspector_coarse_ = false;
}

bool Benchmark::save(const std::string& tail) {
  const auto text = report_ + tail;
  return platform_.write_file(path_.c_str(), {text.begin(), text.end()});
}

void Benchmark::start(Run run) {
  if (owner_.engine().transport_active() || owner_.audio_change_pending_ || owner_.engine_change_pending() || !owner_.loader_->idle() ||
      !owner_.load_queue_.empty()) {
    owner_.message("Stop playback and wait for samples");
    return;
  }
  std::vector<Platform::DirEntry> files;
  if (!platform_.make_dir("benchmarks") || !platform_.list_dir("benchmarks", files)) {
    owner_.message("Cannot open benchmarks folder");
    return;
  }
  unsigned number = unsigned(files.size());
  std::string name;
  do {
    name = "run-" + std::to_string(++number) + ".txt";
  } while (std::any_of(files.begin(), files.end(), [&](const auto& file) { return file.name == name; }));
  path_ = "benchmarks/" + name;
  summary_.clear();
  report_.clear();
  run_ = run;
  live_ = run == Run::Live || run == Run::Calibrate;
  if (run == Run::Calibrate) {
    calibration_ = {};
    preset_ = 1;
  }
  return_row_ = owner_.inspector_selection();
  owner_.close_inspector();
  platform_.audio_close();
#ifdef TWILL_VITA_DEV
  dev::save_counters();
#endif
  platform_.keep_awake(true);
  begin_pass();
}

void Benchmark::begin_pass() {
  const auto& preset = presets[preset_];
  const int level = run_ == Run::Calibrate ? calibration_.level : preset_ == 1 ? level_ : 0;
  rendered_ = actions_ = 0;
  stop_ = false;
  cancel_ = false;
  elapsed_us_ = 0;
  audio_ = {output_rate, safe_? 1024 : 512, 0};
#ifdef __vita__
  cpu_mhz_ = scePowerGetArmClockFrequency();
#endif
  const std::string commit = TWILL_COMMIT;
  const auto build = commit == "unknown" ? TWILL_BUILD_DATE "T" __TIME__ : commit;
  report_ += std::string("build=") + TWILL_VERSION + "@" + build + " workload=" + preset.version +
             " level=" + std::to_string(level) + " mode=" + (safe_ ? "Safe" : "Low") +
             " test=" + (live_ ? "live" : "offline") + " calibration=" + (run_ == Run::Calibrate ? "yes" : "no") +
             " script=" + (live_ ? preset.script : "none") + " cpu_mhz=" + std::to_string(cpu_mhz_) +
             " target_frames=" + std::to_string(passage);
  if (!save(" status=incomplete\n")) return finish("Cannot write report");
#ifdef __vita__
  try {
    prepare_editor(level);
  } catch (const std::exception& e) {
    platform_.log("Benchmark setup: %s", e.what());
    platform_.audio_close();
    editor_.reset();
    finish("Cannot start benchmark");
  }
#else
  prepare_editor(level);
#endif
}

void Benchmark::prepare_editor(int level) {
  editor_ = std::make_unique<App>(platform_);
  editor_->benchmark_pass_ = true;
  editor_->audio_pref_ = safe_ ? 1 : 0;
  editor_->engine_rate_ = owner_.engine().sample_rate();
  editor_->scale_ = owner_.scale_;
  editor_->theme_ = owner_.theme_;
  editor_->init_engine();
  editor_->out_rs_.reset(editor_->engine_rate_, output_rate);
  presets[preset_].build(*editor_, level);
  editor_->init_views();
  editor_->engine().locate(0);
  editor_->engine().play();
#ifdef TWILL_VITA_DEV
  dev::reset_counters();
#endif
  started_us_ = platform_.micros();
  if (live_) {
    platform_.queued_output.reset(passage / audio_.block_frames);
    editor_->audio_ok_ = platform_.audio_open(output_rate, audio_.block_frames, [](void* user, float* buffer, int n) {
      static_cast<Benchmark*>(user)->render(buffer, n);
    }, this);
    audio_ = platform_.audio_info();
    if (!editor_->audio_ok_) return finish_pass("Audio failed. Retry.");
    if (audio_.sample_rate != output_rate || audio_.block_frames <= 0 || action_interval % audio_.block_frames ||
        safe_ != (audio_.queued_frames > 0) || (safe_ && audio_.block_frames != 1024))
      return finish_pass("Buffer unavailable. Switch mode.");
  } else {
    editor_->audio_ok_ = false;
    worker_ = std::thread([this] {
      float buffer[2048];
      const auto begin = std::chrono::steady_clock::now();
      while (!stop_ && rendered_ < passage) render(buffer, audio_.block_frames);
      elapsed_us_ = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - begin).count();
    });
  }
}

void Benchmark::render(float* out, int frames) {
  if (frames > passage - rendered_ || stop_) {
    std::fill_n(out, 2 * frames, 0.f);
    return;
  }
  const auto engine = [](void* user, float* buffer, int n) {
    auto& pass = *static_cast<Benchmark*>(user);
#ifdef TWILL_VITA_DEV
    const auto begin = dev::now();
#endif
    pass.editor_->engine().render(buffer, n);
#ifdef TWILL_VITA_DEV
    dev::record(begin, n, pass.editor_->engine().playing());
#endif
  };
  if (editor_->engine_rate_ == output_rate) engine(this, out, frames);
  else editor_->out_rs_.process(out, frames, engine, this);
  const int end = rendered_ + frames;
  if (live_ && end % action_interval == 0)
    applied_revision_[end / action_interval - 1] = editor_->engine().playing_revision();
  rendered_ = end;
}

void Benchmark::frame(Canvas& canvas, bool cancel) {
  if (cancel || cancel_) return interrupt();
  if (platform_.micros() - started_us_ > 120000000) return finish_pass("Timed out. Retry.");
  const int frames = rendered_.load();
  auto& app = *editor_;
  if (app.size_.w != canvas.width() || app.size_.h != canvas.height()) app.layout(canvas);
  if (live_) {
    if (actions_ && frames >= actions_ * action_interval && applied_revision_[actions_ - 1] != app.snapshot_counter_)
      return finish_pass("Missed edit. Retry.");
    if (frames > actions_ * action_interval) {
      const int deadline = (actions_ + 1) * action_interval;
      if (frames >= deadline) return finish_pass("Missed edit. Retry.");
      presets[preset_].act(app, actions_++);
      if (rendered_ >= deadline) return finish_pass("Missed edit. Retry.");
      app.sync_engine();
    }
    app.engine().collect_garbage();
    app.tick_playback(platform_.micros());
  }
  if (frames >= passage && (!audio_.queued_frames || platform_.queued_output.delivered >= unsigned(passage / audio_.block_frames)))
    return finish_pass();
  if (live_) {
    std::string status = "Live";
    if (run_ == Run::Calibrate)
      status = "Stress " + std::to_string(calibration_.level) + (calibration_.confirming ? " repeat" : "");
    if (status != app.message_text()) app.message(status);
  } else {
    app.message("Offline " + std::to_string(frames * 100 / passage) + "%");
  }
  app.draw(canvas);
}

void Benchmark::interrupt() {
  if (active()) finish_pass("Stopped");
}

void Benchmark::finish_pass(const char* interruption) {
  stop_ = true;
  if (live_) {
    elapsed_us_ = platform_.micros() - started_us_;
    platform_.audio_close();
  } else if (worker_.joinable()) worker_.join();
  const unsigned late = editor_->engine().late_blocks();
  const unsigned renders = unsigned(editor_->engine().callbacks());
  const auto& output = platform_.queued_output;
  const unsigned empty = audio_.queued_frames ? output.empty : 0;
  const unsigned callbacks = audio_.queued_frames ? output.delivered.load() + empty : renders;
  const double seconds = double(rendered_) / output_rate;
  char row[512];
  std::snprintf(row, sizeof row,
                " tracks=%u workers=%d engine_hz=%d output_hz=%d block_frames=%d queued_frames=%d actions=%d audio_s=%.6f "
                "elapsed_us=%llu late=%u renders=%u",
                unsigned(editor_->project().tracks.size()), editor_->engine().workers(),
                editor_->engine().sample_rate(), audio_.sample_rate,
                audio_.block_frames, audio_.queued_frames, actions_, seconds, (unsigned long long)elapsed_us_, late, renders);
  report_ += row;
  if (live_) {
    report_ += " empty=" + std::to_string(empty) + " callbacks=" + std::to_string(callbacks);
    summary_ += "Live late " + count(late, renders) + ", empty " + count(empty, callbacks);
  } else {
    std::snprintf(row, sizeof row, "%.3f", elapsed_us_ ? seconds * 1e6 / elapsed_us_ : 0);
    report_ += std::string(" realtime_x=") + row;
    summary_ = "Offline " + std::string(row) + "x, late " + count(late, renders) + ". ";
  }
  report_ += interruption ? " status=incomplete\n" : " status=complete\n";
  editor_.reset();
  if (!save("")) return finish("Report write failed");
  if (interruption) return finish(std::string("Incomplete: ") + interruption);
  if (run_ == Run::Both && !live_) {
    live_ = true;
    return begin_pass();
  }
  if (run_ == Run::Calibrate) {
    if (calibration_.record(late)) {
      if (!platform_.write_file(saved_level(safe_), {uint8_t('0' + calibration_.level)}))
        return finish("Cannot save stress level");
      level_ = calibration_.level;
      return finish("Saved Stress " + std::to_string(level_));
    }
    if (calibration_.exhausted()) return finish("No repeatable late renders");
    summary_.clear();
    return begin_pass();
  }
  finish("Complete");
}

void Benchmark::finish(std::string result) {
#ifdef TWILL_VITA_DEV
  dev::restore_counters();
#endif
  platform_.keep_awake(owner_.awake_);
  if (!owner_.open_audio()) result += " - audio failed";
  owner_.input_.consume_held();
  menu();
  owner_.menu_panel_ = true;
  owner_.select_inspector_row(return_row_);
  owner_.show_notice(std::move(result), summary_ + " " + path_);
}

}
