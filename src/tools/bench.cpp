// Drawing benchmark: times the canvas primitives and full app frames without a display, so it can
// run over SSH on a device. Usage: twill_bench [width height scale]
#include <algorithm>
#ifdef __linux__
#include <pthread.h>
#include <sched.h>
#endif
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "app/App.h"
#include "app/ArrangementView.h"
#include "app/PianoRollView.h"
#include "engine/Effects.h"
#include "engine/Engine.h"
#include "gfx/Canvas.h"
#include "engine/PlaitsVoice.h"
#include "model/ProjectFile.h"
#include "perf/RenderTrace.h"
#include "platform/null/NullPlatform.h"

namespace {

using Clock = std::chrono::steady_clock;

// TWILL_RT=1: real-time scheduling for the rendering thread and the helpers, as the app has on a
// handheld (needs root, as the handhelds run apps).
void real_time() {
#ifdef __linux__
  sched_param sp{};
  sp.sched_priority = 70;
  pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
#endif
}
void helper_priority(bool on) {  // as the app's: just below the rendering thread
#ifdef __linux__
  sched_param sp{};
  sp.sched_priority = on ? 69 : 0;
  pthread_setschedparam(pthread_self(), on ? SCHED_FIFO : SCHED_OTHER, &sp);
#else
  (void)on;
#endif
}

template <typename F>
void time(const char* what, int reps, F&& f) {
  auto t0 = Clock::now();
  for (int i = 0; i < reps; ++i) f(i);
  double us = std::chrono::duration<double, std::micro>(Clock::now() - t0).count() / reps;
  std::printf("%-34s %9.1f us\n", what, us);
}

int failures = 0;

void check(bool ok, const std::string& what) {
  if (ok) return;
  ++failures;
  std::printf("  FAIL: %s\n", what.c_str());
}

struct Stats {
  std::vector<double> us;
  void add(double v) { us.push_back(v); }
  double percentile(double p) const {
    if (us.empty()) return 0;
    std::vector<double> sorted = us;
    std::sort(sorted.begin(), sorted.end());
    const double at = p * double(sorted.size() - 1);
    const size_t lo = size_t(at);
    const size_t hi = std::min(lo + 1, sorted.size() - 1);
    return sorted[lo] + (sorted[hi] - sorted[lo]) * (at - double(lo));
  }
};

const int kBenchScale[] = {48, 50, 51, 53, 55, 56, 58, 60, 62, 63, 65, 67, 68, 70, 72, 74, 75, 77, 79, 80, 82, 84};
constexpr int kBenchScaleCount = int(sizeof(kBenchScale) / sizeof(kBenchScale[0]));

void bench_notes(twill::Clip& clip, int count, int degree, int span, int seed) {
  if (count <= 0 || clip.length <= 0 || span <= 0) return;
  const twill::Tick step = std::max<twill::Tick>(1, clip.length / count);
  const twill::Tick length = std::max<twill::Tick>(1, step / 2);
  for (int i = 0; i < count; ++i) {
    twill::Note n;
    n.id = clip.next_note_id++;
    const twill::Tick jitter = step > 3 ? twill::Tick((i * 7 + seed) % (step / 3)) : 0;
    n.start = std::min<twill::Tick>(clip.length - length, twill::Tick(i) * step + jitter);
    n.length = length;
    n.pitch = uint8_t(kBenchScale[(degree + (i * 5 + seed) % span) % kBenchScaleCount]);
    n.velocity = uint8_t(70 + (i * 7 + seed) % 50);
    clip.notes.push_back(n);
  }
  clip.sort();
}

int bench_shift_pitch(int pitch, int rows, bool folded) {
  if (!folded) return std::max(0, std::min(127, pitch + rows));
  for (int i = 0; i < kBenchScaleCount; ++i) {
    if (kBenchScale[i] != pitch) continue;
    const int next = std::max(0, std::min(kBenchScaleCount - 1, i + rows));
    return kBenchScale[next];
  }
  return std::max(0, std::min(127, pitch + rows));
}

twill::Project make_bench_project(const char* name, int tracks, int bars, int notes_per_clip,
                                  int first_clip_notes, int first_clip_bars = 4) {
  twill::Project p;
  p.name = name;
  p.tempo = 120;
  p.scale = twill::ScaleType::Minor;
  p.loop_end = twill::Tick(bars) * p.bar_ticks();
  const twill::Tick bar = p.bar_ticks(), clip_length = 4 * bar;
  for (int t = 0; t < tracks; ++t) {
    twill::Track track;
    track.name = "Bench " + std::to_string(t + 1);
    track.colour = uint32_t(t % 8);
    track.macro.engine = 8 + t % 8;
    track.voices = t % 2 ? 1 : 3;
    p.tracks.push_back(track);
  }
  const int clips_per_track = std::max(1, bars / 4);
  for (int t = 0; t < tracks; ++t) {
    for (int i = 0; i < clips_per_track; ++i) {
      const twill::Tick at = twill::Tick(i) * clip_length;
      if (at + clip_length > twill::Tick(bars) * bar) break;
      const bool short_first = t == 0 && i == 0 && first_clip_bars < 4;
      const twill::Tick length = short_first ? twill::Tick(first_clip_bars) * bar : clip_length;
      twill::Clip& clip = p.add_clip(t, length);
      const bool dense = t == 0 && i == 0 && first_clip_notes > 0;
      bench_notes(clip, dense ? first_clip_notes : notes_per_clip, dense ? 7 : 7 + (t * 2) % 11, dense ? 6 : 12,
                  t * 17 + i * 5);
      p.tracks[size_t(t)].arrangement.push_back({at, clip.id, 0, length});
    }
  }
  return p;
}

struct Workload {
  int tracks = 0, clips = 0, bars = 0, notes = 0;
  int visible_clips = -1, visible_notes = -1, selected = -1;
  const char* note_scope = "notes";
};

struct Session {
  twill::NullPlatform platform;
  twill::Canvas canvas;
  twill::App app;
  twill::InputState input;

  Session(int w, int h, float scale, const twill::Project& project)
      : platform(w, h, scale), app(platform) {
    canvas.resize(w, h);
    platform.files["autosave.twill"] = twill::save_project(project);
    check(app.start(), "the benchmark app did not start");
    check(app.project().tracks.size() == project.tracks.size() &&
              app.project().clips.size() == project.clips.size(),
          "the fixture did not load");
    check(frame(0), "the first frame asked the app to quit");
    canvas.take_dirty();
  }
  ~Session() { app.stop(); }

  bool frame(uint32_t held) {
    platform.set_held(held);
    platform.poll_input(input);
    return app.frame(input, canvas);
  }

  void wheel(float dx, float dy) {
    const twill::Rect content = app.content_rect();
    twill::PointerEvent event;
    event.type = twill::PointerEvent::Wheel;
    event.source = twill::PointerEvent::Mouse;
    event.x = content.x + content.w / 2;
    event.y = content.y + content.h / 2;
    event.wheel_x = dx;
    event.wheel_y = dy;
    platform.pointer.push_back(event);
  }
};

bool content_redrawn(Session& s, const std::vector<twill::Rect>& dirty) {
  const twill::Rect content = s.app.content_rect();
  for (const twill::Rect& r : dirty)
    if (!r.intersect(content).empty()) return true;
  return false;
}

Workload arrangement_workload(Session& s) {
  Workload w;
  const twill::Project& p = s.app.project();
  w.tracks = int(p.tracks.size());
  w.bars = int((p.song_end() + p.bar_ticks() - 1) / p.bar_ticks());
  w.visible_clips = 0;
  for (int t = 0; t < int(p.tracks.size()); ++t) {
    w.clips += int(p.tracks[size_t(t)].arrangement.size());
    for (const twill::Placement& pl : p.tracks[size_t(t)].arrangement) {
      if (!s.app.arrangement().bar_rect(t, int(pl.start / p.bar_ticks())).empty()) ++w.visible_clips;
    }
  }
  for (const twill::Clip& c : p.clips) w.notes += int(c.notes.size());
  w.selected = int(s.app.arrangement().selected_count());
  return w;
}

Workload roll_workload(Session& s) {
  Workload w;
  const twill::Project& p = s.app.project();
  const twill::Clip* clip = s.app.open_clip();
  w.tracks = int(p.tracks.size());
  w.bars = int((p.song_end() + p.bar_ticks() - 1) / p.bar_ticks());
  for (const twill::Track& t : p.tracks) w.clips += int(t.arrangement.size());
  w.notes = clip ? int(clip->notes.size()) : 0;
  w.note_scope = "clip notes";
  w.visible_notes = 0;
  if (clip) {
    for (const twill::Note& n : clip->notes)
      if (!s.app.roll().cell_rect(n.start, n.pitch).empty()) ++w.visible_notes;
  }
  w.selected = int(s.app.roll().selection().size());
  return w;
}

enum class EditOutcome { Applied, Rejected, Unexpected };

struct CaseResult {
  Stats stats;
  int operations = 0, redrawn = 0, applied = 0, rejected = 0, unexpected = 0;
  bool edit = false;
  void add(double us, bool redrew) {
    stats.add(us);
    ++operations;
    if (redrew) ++redrawn;
  }
};

void report(const char* name, const Workload& w, const CaseResult& r) {
  std::printf("%s\n", name);
  std::printf("  workload: %d tracks, %d clips, %d bars, %d %s", w.tracks, w.clips, w.bars, w.notes, w.note_scope);
  if (w.visible_clips >= 0) std::printf(", %d visible clips", w.visible_clips);
  if (w.visible_notes >= 0) std::printf(", %d visible notes", w.visible_notes);
  if (w.selected >= 0) std::printf(", %d selected", w.selected);
  std::printf("\n");
  std::printf("  %d %s, %d redraws", r.operations, r.edit ? "edits" : "frames", r.redrawn);
  if (r.edit) std::printf(" (%d applied, %d rejected)", r.applied, r.rejected);
  std::printf("; median %.1f us, p95 %.1f us per %s\n", r.stats.percentile(0.5), r.stats.percentile(0.95),
              r.edit ? "edit" : "frame");
  check(r.redrawn == r.operations, std::string(name) + ": a redraw was skipped");
  if (r.edit) {
    check(r.unexpected == 0, std::string(name) + ": an edit had an unexpected result");
    check(r.applied + r.rejected == r.operations, std::string(name) + ": an edit had no result");
  }
}

CaseResult run_frames(Session& s, const char* name, int reps, const Workload& workload,
                      const std::function<uint32_t(int)>& input,
                      const std::function<void(int)>& prepare = {}) {
  CaseResult r;
  for (int i = 0; i < reps; ++i) {
    if (prepare) prepare(i);
    s.canvas.take_dirty();
    const auto t0 = Clock::now();
    const bool alive = s.frame(input(i));
    const double us = std::chrono::duration<double, std::micro>(Clock::now() - t0).count();
    const std::vector<twill::Rect> dirty = s.canvas.take_dirty();
    r.add(us, alive && content_redrawn(s, dirty));
    check(alive, std::string(name) + ": the app asked to quit");
  }
  report(name, workload, r);
  return r;
}

CaseResult run_edits(Session& s, const char* name, int reps, const Workload& workload,
                     const std::function<void(int)>& setup, const std::function<bool(int)>& edit,
                     const std::function<EditOutcome(int)>& verify, const std::function<void(int)>& cleanup) {
  CaseResult r;
  r.edit = true;
  for (int i = 0; i < reps; ++i) {
    if (setup) setup(i);
    s.canvas.take_dirty();
    const auto t0 = Clock::now();
    const bool alive = edit(i);
    const double us = std::chrono::duration<double, std::micro>(Clock::now() - t0).count();
    const std::vector<twill::Rect> dirty = s.canvas.take_dirty();
    r.add(us, content_redrawn(s, dirty));
    if (!alive) {
      ++r.unexpected;
    } else {
      const EditOutcome outcome = verify(i);
      if (outcome == EditOutcome::Applied) ++r.applied;
      else if (outcome == EditOutcome::Rejected) ++r.rejected;
      else ++r.unexpected;
    }
    if (cleanup) cleanup(i);
  }
  report(name, workload, r);
  return r;
}

void show_roll(Session& s) {
  if (s.app.project().tracks.empty()) {
    check(false, "the piano roll fixture has no track");
    return;
  }
  const auto& arrangement = s.app.project().tracks[0].arrangement;
  if (arrangement.empty()) {
    check(false, "the piano roll fixture has no clip");
    return;
  }
  s.app.open(0, arrangement.front());
  s.app.show(twill::App::View::PianoRoll);
  check(s.frame(0), "opening the piano roll asked the app to quit");
  s.canvas.take_dirty();
}

void set_fold(Session& s, bool fold) {
  s.app.toggle_screen_menu();
  const auto& fields = s.app.inspector_fields();
  int row = -1;
  for (int i = 0; i < int(fields.size()); ++i)
    if (fields[size_t(i)].label == "Fold to scale") row = i;
  check(row >= 0, "the clip settings have no Fold to scale row");
  if (row >= 0) {
    fields[size_t(row)].adjust(1, false);
    check(fields[size_t(row)].value() == (fold ? "On" : "Off"), "the folded view did not change");
  }
  s.app.toggle_screen_menu();
  check(s.frame(0), "closing the clip settings asked the app to quit");
  s.canvas.take_dirty();
}

void select_arrangement_bars(Session& s, int last_cursor_bar) {
  check(s.frame(twill::kY), "selecting clips asked the app to quit");
  for (int t = 1; t < int(s.app.project().tracks.size()); ++t) {
    s.frame(twill::kY | twill::kDown);
    s.frame(twill::kY);
  }
  for (int b = 0; b < last_cursor_bar; ++b) {
    s.frame(twill::kY | twill::kRight);
    s.frame(twill::kY);
  }
  s.frame(0);
  s.canvas.take_dirty();
}

void select_all_arrangement(Session& s) {
  const twill::Tick bar = s.app.project().bar_ticks();
  select_arrangement_bars(s, int((s.app.project().song_end() - 1) / bar));
}

void select_all_before_last_arrangement(Session& s) {
  const twill::Tick bar = s.app.project().bar_ticks();
  int last_start = 0;
  for (const twill::Track& t : s.app.project().tracks)
    for (const twill::Placement& pl : t.arrangement) last_start = std::max(last_start, int(pl.start / bar));
  select_arrangement_bars(s, last_start - 1);
}

void editor_benchmarks(int w, int h, float scale) {
  std::printf("\neditor workloads: fixture setup and app startup are excluded; times are per operation\n");
  constexpr int reps = 100;
  const twill::Project small = make_bench_project("Bench small", 2, 8, 12, 0);
  const twill::Project large_sparse = make_bench_project("Bench large sparse", 8, 64, 16, 0);
  const twill::Project large_dense = make_bench_project("Bench large dense", 8, 64, 16, 384);
  const twill::Project spaced = make_bench_project("Bench spaced", 8, 64, 16, 0, 1);

  auto roll_redraw = [&](const char* name, const twill::Project& fixture, bool fold, bool all) {
    Session s(w, h, scale, fixture);
    show_roll(s);
    if (fold) set_fold(s, true);
    if (all) {
      s.app.roll().select_all();
      s.frame(0);
      s.canvas.take_dirty();
    }
    const Workload workload = roll_workload(s);
    if (all) check(workload.notes > 0 && workload.selected == workload.notes,
                   std::string(name) + ": not every note was selected");
    run_frames(s, name, reps, workload,
               [](int i) { return i % 2 ? uint32_t(twill::kLeft) : uint32_t(twill::kRight); });
  };

  roll_redraw("piano roll redraw: small sparse, unfolded, empty selection", small, false, false);
  roll_redraw("piano roll redraw: large sparse, unfolded, empty selection", large_sparse, false, false);
  roll_redraw("piano roll redraw: large sparse, folded, empty selection", large_sparse, true, false);
  roll_redraw("piano roll redraw: large dense, unfolded, empty selection", large_dense, false, false);
  roll_redraw("piano roll redraw: large dense, folded, empty selection", large_dense, true, false);
  roll_redraw("piano roll redraw: large dense, unfolded, full selection", large_dense, false, true);
  roll_redraw("piano roll redraw: large dense, folded, full selection", large_dense, true, true);

  auto roll_edit = [&](const char* name, const twill::Project& fixture, bool fold) {
    Session s(w, h, scale, fixture);
    show_roll(s);
    if (fold) set_fold(s, true);
    s.app.roll().select_all();
    s.frame(0);
    s.canvas.take_dirty();
    const Workload workload = roll_workload(s);
    check(workload.notes > 0 && workload.selected == workload.notes,
          std::string(name) + ": not every note was selected");
    std::map<uint32_t, int> pitches;
    if (const twill::Clip* clip = s.app.open_clip())
      for (const twill::Note& n : clip->notes) pitches[n.id] = n.pitch;
    const size_t note_count = pitches.size();
    run_edits(
        s, name, reps, workload, [&](int) { s.frame(twill::kB); },
        [&](int i) {
          const int delta = i % 2 ? 1 : -1;
          return s.frame(twill::kB | (delta > 0 ? twill::kUp : twill::kDown));
        },
        [&](int i) {
          const int delta = i % 2 ? 1 : -1;
          const twill::Clip* clip = s.app.open_clip();
          if (!clip || clip->notes.size() != note_count) return EditOutcome::Unexpected;
          for (const twill::Note& n : clip->notes) {
            auto it = pitches.find(n.id);
            if (it == pitches.end() || n.pitch != bench_shift_pitch(it->second, delta, fold))
              return EditOutcome::Unexpected;
          }
          for (auto& item : pitches) item.second = bench_shift_pitch(item.second, delta, fold);
          return EditOutcome::Applied;
        },
        [&](int) { s.frame(0); });
    check(int(s.app.roll().selection().size()) == int(note_count), std::string(name) + ": the selection changed");
  };

  roll_edit("piano roll edit: large dense, unfolded, full selection pitch move", large_dense, false);
  roll_edit("piano roll edit: large dense, folded, full selection pitch move", large_dense, true);

  auto arrangement_redraw = [&](const char* name, const twill::Project& fixture, bool all, bool full_redraw) {
    Session s(w, h, scale, fixture);
    if (all) select_all_arrangement(s);
    if (full_redraw) {
      s.wheel(-1000, 1000);
      check(s.frame(0), std::string(name) + ": scrolling the arrangement asked the app to quit");
      s.canvas.take_dirty();
    }
    const Workload workload = arrangement_workload(s);
    check(!all || s.app.arrangement().selected_count() == workload.clips,
          std::string(name) + ": not every clip was selected");
    if (full_redraw) {
      run_frames(s, name, reps, workload, [](int) { return 0u; },
                 [&](int i) { s.wheel(i % 2 ? -1.f : 1.f, 0); });
    } else {
      run_frames(s, name, reps, workload,
                 [](int i) { return i % 2 ? uint32_t(twill::kLeft) : uint32_t(twill::kRight); });
    }
  };

  arrangement_redraw("arrangement redraw: small sparse, empty selection", small, false, false);
  arrangement_redraw("arrangement redraw: large sparse, empty selection", large_sparse, false, false);
  arrangement_redraw("arrangement redraw: large sparse, full selection", large_sparse, true, true);

  {
    Session s(w, h, scale, spaced);
    const Workload workload = arrangement_workload(s);
    const twill::Tick bar = s.app.project().bar_ticks();
    const auto& track = s.app.project().tracks[0].arrangement;
    const size_t count = track.size();
    const uint32_t clip_id = track.front().clip_id;
    run_edits(
        s, "arrangement edit: large, clip move accepted", reps, workload,
        [&](int) { s.frame(twill::kB); },
        [&](int i) { return s.frame(twill::kB | (i % 2 == 0 ? twill::kRight : twill::kLeft)); },
        [&](int i) {
          const bool right = i % 2 == 0;
          const auto& arrangement = s.app.project().tracks[0].arrangement;
          return arrangement.size() == count && arrangement.front().clip_id == clip_id &&
                         arrangement.front().length == bar && arrangement.front().start == (right ? bar : 0)
                     ? EditOutcome::Applied
                     : EditOutcome::Unexpected;
        },
        [&](int) { s.frame(0); });
  }

  auto selection_edit = [&](const char* name, bool accepted) {
    Session s(w, h, scale, large_sparse);
    if (accepted) select_all_arrangement(s);
    else select_all_before_last_arrangement(s);
    const Workload workload = arrangement_workload(s);
    const int selected_before = s.app.arrangement().selected_count();
    check(selected_before == (accepted ? workload.clips : workload.clips - workload.tracks),
          std::string(name) + ": the selection does not match the case");
    std::vector<std::vector<twill::Tick>> before;
    for (const twill::Track& t : s.app.project().tracks) {
      std::vector<twill::Tick> starts;
      for (const twill::Placement& pl : t.arrangement) starts.push_back(pl.start);
      before.push_back(std::move(starts));
    }
    const twill::Tick bar = s.app.project().bar_ticks();
    run_edits(
        s, name, reps, workload, [&](int) { s.frame(twill::kB); },
        [&](int i) {
          const bool move_right = !accepted || i % 2 == 0;
          return s.frame(twill::kB | (move_right ? twill::kRight : twill::kLeft));
        },
        [&](int i) {
          const bool move_right = !accepted || i % 2 == 0;
          const int offset = accepted && move_right ? 1 : 0;
          const auto& tracks = s.app.project().tracks;
          bool matched = tracks.size() == before.size();
          for (size_t t = 0; matched && t < tracks.size(); ++t) {
            matched = tracks[t].arrangement.size() == before[t].size();
            for (size_t j = 0; matched && j < before[t].size(); ++j) {
              const twill::Tick want = before[t][j] + twill::Tick(offset) * bar;
              matched = tracks[t].arrangement[j].start == want;
            }
          }
          if (!matched) return EditOutcome::Unexpected;
          if (!accepted && s.app.message_text() != "No room to move them") return EditOutcome::Unexpected;
          return accepted ? EditOutcome::Applied : EditOutcome::Rejected;
        },
        [&](int) { s.frame(0); });
    check(s.app.arrangement().selected_count() == selected_before,
          std::string(name) + ": the selection changed");
  };

  selection_edit("arrangement edit: large, all clips move one bar", true);
  selection_edit("arrangement edit: large, all but the last clips blocked at the end", false);
}

void add_trace_block(twill::perf::TraceScenario& scenario, uint32_t block, uint64_t start, uint64_t length) {
  using namespace twill::perf;
  scenario.events.push_back(TraceEvent{TraceKind::Block, TraceStage::Setup, block, 0, start, start + length});
  scenario.events.push_back(TraceEvent{TraceKind::Stage, TraceStage::Setup, block, 0, start, start + 5});
  scenario.events.push_back(
      TraceEvent{TraceKind::Stage, TraceStage::Schedule, block, 0, start + 5, start + 15});
  scenario.events.push_back(
      TraceEvent{TraceKind::Stage, TraceStage::Dispatch, block, 0, start + 15, start + length});
}

void add_trace_worker(twill::perf::TraceScenario& scenario, uint16_t worker, twill::perf::TraceKind kind,
                      uint64_t begin, uint64_t end) {
  scenario.events.push_back(
      twill::perf::TraceEvent{kind, twill::perf::TraceStage::Setup, 0, worker, begin, end});
}

void render_trace_benchmark() {
  using namespace twill::perf;
  TraceScenario serial;
  serial.name = "deadline-serial";
  serial.workers = 1;
  serial.budget = 100;
  add_trace_block(serial, 0, 0, 80);
  add_trace_block(serial, 1, 80, 100);
  add_trace_block(serial, 2, 180, 120);
  add_trace_worker(serial, 0, TraceKind::WorkerBusy, 0, 80);
  add_trace_worker(serial, 0, TraceKind::WorkerBusy, 80, 180);
  add_trace_worker(serial, 0, TraceKind::WorkerBusy, 180, 300);

  TraceScenario three;
  three.name = "deadline-three-workers";
  three.workers = 3;
  three.budget = 100;
  add_trace_block(three, 0, 0, 80);
  add_trace_block(three, 1, 0, 100);
  add_trace_block(three, 2, 0, 120);
  add_trace_worker(three, 0, TraceKind::WorkerBusy, 0, 80);
  add_trace_worker(three, 0, TraceKind::WorkerWait, 80, 120);
  add_trace_worker(three, 1, TraceKind::WorkerBusy, 0, 100);
  add_trace_worker(three, 1, TraceKind::WorkerWait, 100, 120);
  add_trace_worker(three, 2, TraceKind::WorkerBusy, 0, 120);

  TraceScenario overlap;
  overlap.name = "overlap-two-workers";
  overlap.workers = 2;
  overlap.budget = 100;
  add_trace_worker(overlap, 0, TraceKind::WorkerBusy, 0, 60);
  add_trace_worker(overlap, 0, TraceKind::WorkerWait, 60, 100);
  add_trace_worker(overlap, 1, TraceKind::WorkerWait, 0, 20);
  add_trace_worker(overlap, 1, TraceKind::WorkerBusy, 20, 100);

  std::printf("\nrender traces: virtual ticks, 100-tick block budget\n");
  for (const TraceScenario& scenario : {serial, three, overlap}) {
    const ScenarioSummary summary = summarize(scenario);
    std::printf("  %-22s %u blocks, %u misses, %llu excess; median %llu, p95 %llu, p99 %llu, max %llu\n",
                scenario.name.c_str(), summary.blocks, summary.misses,
                static_cast<unsigned long long>(summary.excess), static_cast<unsigned long long>(summary.median),
                static_cast<unsigned long long>(summary.p95), static_cast<unsigned long long>(summary.p99),
                static_cast<unsigned long long>(summary.max));
    std::printf("  %-22s %llu busy, %llu wait, %llu idle, %llu elapsed worker-ticks\n", "",
                static_cast<unsigned long long>(summary.busy), static_cast<unsigned long long>(summary.wait),
                static_cast<unsigned long long>(summary.idle), static_cast<unsigned long long>(summary.elapsed));
  }
}

}  // namespace

int main(int argc, char** argv) {
  int w = argc > 2 ? std::atoi(argv[1]) : 1024;
  int h = argc > 2 ? std::atoi(argv[2]) : 768;
  float s = argc > 3 ? float(std::atof(argv[3])) : 2.0f;
  std::printf("canvas %dx%d, scale %.2f\n", w, h, s);

  twill::Canvas c;
  c.resize(w, h);
  const twill::Rect all{0, 0, w, h};
  const twill::Color solid = twill::Color::rgb(0x336699), translucent = solid.with_alpha(40);
  const twill::Font& font = twill::Font::get(twill::FontFace::Regular, 13 * s);

  time("fill full screen (opaque)", 50, [&](int) { c.fill(all, solid); });
  time("fill full screen (alpha)", 20, [&](int) { c.fill(all, translucent); });
  time("100 rounded rects 60x24", 50, [&](int i) {
    for (int k = 0; k < 100; ++k) c.fill_rounded(twill::Rect{(k * 37 + i) % (w - 60), (k * 53) % (h - 24), 60, 24}, 3 * s, solid);
  });
  time("100 short strings", 50, [&](int) {
    for (int k = 0; k < 100; ++k) c.text(font, 10, 30 + (k * 7) % (h - 40), "Hello, piano roll 123", solid);
  });
  c.take_dirty();

  // Full app frames: the arrangement, then the piano roll (Select + Right switches).
  twill::NullPlatform platform(w, h, s);
  twill::App app(platform);
  app.start();
  twill::InputState in;
  auto frame = [&](uint32_t held) {
    platform.set_held(held);
    platform.advance_ms(16);
    platform.poll_input(in);
    app.frame(in, c);
    c.take_dirty();
  };
  frame(0);
  time("full frame: arrangement", 20, [&](int i) {
    frame(i % 2 ? twill::kDown : 0);  // moving the cursor redraws the view
  });
  frame(twill::kSelect);
  frame(twill::kSelect | twill::kRight);
  frame(0);
  time("full frame: piano roll", 20, [&](int i) { frame(i % 2 ? twill::kRight : 0); });
  app.stop();

  editor_benchmarks(w, h, s);
  render_trace_benchmark();

  // Each macro-oscillator engine alone: one held voice, 2 s of audio. Percent of one core.
  if (std::getenv("TWILL_ENGINES")) {
    for (int e = 0; e < twill::PlaitsVoice::kNumEngines; ++e) {
      twill::PlaitsVoice voice;
      twill::MacroParams p;
      p.engine = e;
      p.note = 48;
      voice.note_on();
      float out[256], aux[256];
      const int blocks = 2 * 48000 / 256;
      auto t0 = Clock::now();
      for (int b = 0; b < blocks; ++b) voice.render(p, out, aux, 256);
      const double us = std::chrono::duration<double, std::micro>(Clock::now() - t0).count();
      std::printf("  engine %2d %-18s %5.1f%%\n", e, twill::PlaitsVoice::engine_name(e), 100 * us / 2e6);
    }
  }

  // The reverb alone, clean and Lo-fi: a 256-frame block with something on its send.
  for (int lofi = 0; lofi < 2; ++lofi) {
    twill::Effects fx;
    twill::MixSettings m;
    m.reverb_lofi = lofi == 1;
    std::vector<float> none(512, 0.0f), in(512), out(512);
    for (int i = 0; i < 512; ++i) in[size_t(i)] = 0.3f * float((i * 7919) % 200 - 100) / 100;
    time(lofi ? "reverb Lo-fi, 256 frames" : "reverb clean, 256 frames", 4000,
         [&](int) { fx.process(m, 120, none.data(), none.data(), in.data(), out.data(), 256); });
  }

  // The engine on the demo song: 10 s of audio with reverb and delay sends on, in 256-frame blocks.
  {
    twill::Project song = app.project();
    for (size_t t = 0; t < song.tracks.size(); ++t) {
      song.tracks[t].send_reverb = t % 2 ? 0.3f : 0.0f;
      song.tracks[t].send_delay = t % 3 == 0 ? 0.2f : 0.0f;
      song.tracks[t].send_chorus = t == 4 ? 0.3f : 0.0f;
    }
    song.loop = true;
    // TWILL_SOLO=n plays only track n; TWILL_DRY=1 turns the sends off. For finding what costs what.
    if (const char* solo = std::getenv("TWILL_SOLO")) {
      const size_t keep = size_t(std::atoi(solo));
      for (size_t t = 0; t < song.tracks.size(); ++t)
        if (t != keep) song.tracks[t].arrangement.clear();
    }
    if (std::getenv("TWILL_DRY"))
      for (auto& t : song.tracks) t.send_reverb = t.send_delay = t.send_chorus = 0;
    twill::Engine engine(platform.max_voices());
    engine.submit(twill::build_snapshot(song, platform.max_tracks(), 1));
    engine.play();
    std::vector<float> buf(512);
    const int blocks = 10 * 48000 / 256;
    std::vector<double> times(size_t(blocks), 0.0);
    std::vector<int> voices(size_t(blocks), 0);
    double total = 0;
    for (int b = 0; b < blocks; ++b) {
      auto t0 = Clock::now();
      engine.render(buf.data(), 256);
      times[size_t(b)] = std::chrono::duration<double, std::micro>(Clock::now() - t0).count();
      voices[size_t(b)] = engine.active_voices();
      total += times[size_t(b)];
    }
    const double budget = 1e6 * 256 / 48000;
    const int over_half = int(std::count_if(times.begin(), times.end(), [&](double t) { return t > budget / 2; }));
    const int first_slow = int(std::max_element(times.begin(), times.end()) - times.begin());
    std::vector<double> sorted = times;
    std::sort(sorted.begin(), sorted.end());
    std::printf("engine, demo song with effects: %.1f%% of a core on average\n", 100 * total / blocks / budget);
    std::printf("  median %.1f%%, 99th percentile %.1f%%, worst %.1f%% (block %d of %d), %d blocks over 50%%\n",
                100 * sorted[sorted.size() / 2] / budget, 100 * sorted[sorted.size() * 99 / 100] / budget,
                100 * sorted.back() / budget, first_slow, blocks, over_half);
    if (std::getenv("TWILL_DETAIL")) {
      std::vector<int> order(static_cast<size_t>(blocks));
      for (int b = 0; b < blocks; ++b) order[size_t(b)] = b;
      std::sort(order.begin(), order.end(), [&](int a, int b) { return times[size_t(a)] > times[size_t(b)]; });
      for (int k = 0; k < 12; ++k) {
        const int b = order[size_t(k)];
        std::printf("  block %4d: %5.1f%%, %d voices (neighbours %d, %d)\n", b, 100 * times[size_t(b)] / budget,
                    voices[size_t(b)], b > 0 ? voices[size_t(b - 1)] : 0, b + 1 < blocks ? voices[size_t(b + 1)] : 0);
      }
      int maxv = 0;
      for (int v : voices) maxv = std::max(maxv, v);
      std::printf("  most voices at once: %d\n", maxv);
    }
  }
  // The comparison for engine changes (multicore): the demo song with its sends ("demo"), and with a
  // second Chords and Pad ("heavy": 8 tracks, a handheld's most), with a handheld's 32 voices, in
  // 256-frame blocks (the Brick Pro's) and 1024 (KNULLI on the original Brick), 10 s each.
  // Percentages are of the block's time; the worst block is what decides a dropout.
  // TWILL_THREADS: helper threads rendering voices (multicore), 0 by default.
  const int threads = std::getenv("TWILL_THREADS") ? std::atoi(std::getenv("TWILL_THREADS")) : 0;
  const bool rt = std::getenv("TWILL_RT") != nullptr;
  if (rt) real_time();
  std::printf("compare: %d helper threads%s\n", threads, rt ? ", real-time" : "");
  for (int doubled = 0; doubled < 2; ++doubled)
    for (int block : {256, 1024}) {
      twill::Project song = app.project();
      for (size_t t = 0; t < song.tracks.size(); ++t) {
        song.tracks[t].send_reverb = t % 2 ? 0.3f : 0.0f;
        song.tracks[t].send_delay = t % 3 == 0 ? 0.2f : 0.0f;
        song.tracks[t].send_chorus = t == 4 ? 0.3f : 0.0f;
      }
      if (doubled) {
        // A second Chords and Pad (the polyphonic ones): 8 tracks, a handheld's most.
        const size_t n = song.tracks.size();
        for (size_t t = 0; t < n; ++t)
          if (song.tracks[t].name == "Chords" || song.tracks[t].name == "Pad") song.tracks.push_back(song.tracks[t]);
      }
      song.loop = true;
      twill::Engine engine(32);  // a handheld's voices
      engine.start_workers(threads, rt ? helper_priority : nullptr);
      engine.submit(twill::build_snapshot(song, platform.max_tracks(), 1));
      engine.play();
      std::vector<float> buf(size_t(2 * block));
      const int blocks = 10 * 48000 / block;
      std::vector<double> times;
      int maxv = 0;
      // Paced as a sound device would: each block starts when it's due, not at once after the last
      // (real-time threads busy all the time would be throttled, which a real callback isn't).
      const auto start = Clock::now();
      const auto period = std::chrono::microseconds(1000000LL * block / 48000);
      for (int b = 0; b < blocks; ++b) {
        std::this_thread::sleep_until(start + period * b);
        auto t0 = Clock::now();
        engine.render(buf.data(), block);
        times.push_back(std::chrono::duration<double, std::micro>(Clock::now() - t0).count());
        maxv = std::max(maxv, engine.active_voices());
      }
      const double budget = 1e6 * block / 48000;
      double total = 0;
      for (double t : times) total += t;
      const int worst_at = int(std::max_element(times.begin(), times.end()) - times.begin());
      std::vector<double> later(times.begin() + 1, times.end());  // all but the first block
      std::sort(times.begin(), times.end());
      std::sort(later.begin(), later.end());
      std::printf("compare: %-7s %4d frames, %2zu tracks, %2d voices: average %5.1f%%, 99th %5.1f%%, worst %5.1f%% "
                  "(block %d), worst after the first %5.1f%%\n",
                  doubled ? "heavy" : "demo", block, song.tracks.size(), maxv, 100 * total / blocks / budget,
                  100 * times[times.size() * 99 / 100] / budget, 100 * times.back() / budget, worst_at,
                  100 * later.back() / budget);
    }
  if (failures) {
    std::printf("editor benchmark: %d check(s) failed\n", failures);
    return 1;
  }
  std::printf("editor benchmark: every view and edit matched its expected result\n");
  return 0;
}
