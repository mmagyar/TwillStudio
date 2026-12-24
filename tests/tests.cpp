// Headless tests (design §10): scheduler timing, the snapshot hand-off between threads, project
// files, undo, and golden renders. No display or sound device needed, so they also run on a
// handheld over SSH.
//
//   twill_tests [--golden-dir DIR] [--update-golden] [name-filter]
#include <atomic>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <complex>
#include <memory>
#include <cstdio>
#include <cstring>
#include <cctype>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <dirent.h>
#ifdef __linux__
#include <sched.h>
#endif
#include <sys/stat.h>
#include <unistd.h>

#include <sstream>
#include "app/App.h"
#include "app/Benchmark.h"
#include "app/Paper.h"
#include "app/ArrangementView.h"
#include "app/InstrumentView.h"
#include "app/Recorder.h"
#include "app/PresetLoader.h"
#include "platform/sdl2/AlsaCapture.h"
#include "platform/sdl2/PowerSupply.h"
#include "engine/Resampler.h"
#include "engine/Sample.h"
#include "app/MixerView.h"
#include "app/PianoRollView.h"
#include "app/FactorySounds.h"
#include "app/ClockFollower.h"
#include "app/SongNames.h"
#include "app/MidiSender.h"
#include "engine/Dispatch.h"
#include "engine/Effects.h"
#include "engine/Engine.h"
#include "audio/SafeSlotQueue.h"
#include "audio/UiStallGuard.h"
#include "engine/PlaitsVoice.h"
#include "engine/VoiceDsp.h"
#include "model/Multisample.h"
#include "engine/Sample.h"
#include "model/Edit.h"
#include "model/ProjectFile.h"
#include "perf/RenderTrace.h"
#include "plaits/dsp/voice.h"
#include "platform/null/NullPlatform.h"
#include "plaits/dsp/engine/wavetable_engine.h"
#include "plaits/resources.h"

namespace {

int g_failures = 0;
std::string g_golden_dir =
#ifdef TWILL_GOLDEN_DIR
    TWILL_GOLDEN_DIR;
#else
    "tests/golden";
#endif
bool g_update_golden = false;

#define CHECK(cond)                                                              \
  do {                                                                           \
    if (!(cond)) {                                                               \
      std::printf("    FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
      ++g_failures;                                                              \
    }                                                                            \
  } while (0)

#define CHECK_MSG(cond, ...)                                                     \
  do {                                                                           \
    if (!(cond)) {                                                               \
      std::printf("    FAILED %s:%d: %s: ", __FILE__, __LINE__, #cond);          \
      std::printf(__VA_ARGS__);                                                  \
      std::printf("\n");                                                         \
      ++g_failures;                                                              \
    }                                                                            \
  } while (0)

using twill::Tick;
constexpr Tick Q = twill::kTicksPerQuarter;
constexpr int kRate = twill::Engine::kSampleRate;

// A project with `tracks` macro tracks, each with one clip of `clip_len` placed from 0 for
// `placed_len`.
twill::Project make_project(int tracks = 1, Tick clip_len = 16 * Q, Tick placed_len = 16 * Q) {
  twill::Project p;
  p.loop = false;
  for (int i = 0; i < tracks; ++i) {
    twill::Track t;
    t.name = "Track " + std::to_string(i + 1);
    p.tracks.push_back(t);
    twill::Clip& c = p.add_clip(i, clip_len);
    p.tracks[i].arrangement.push_back(twill::Placement{0, c.id, 0, placed_len});
  }
  return p;
}

twill::Note note_at(Tick start, uint8_t pitch = 60, Tick length = Q / 2) {
  twill::Note n;
  n.start = start;
  n.pitch = pitch;
  n.length = length;
  return n;
}

struct Recorder : twill::Engine::Observer {
  struct On {
    int track;
    uint8_t pitch;
    uint64_t sample;
    twill::MacroParams params;
  };
  std::vector<On> ons;
  void note_on(int track, uint8_t pitch, uint64_t sample, const twill::MacroParams& p) override {
    ons.push_back(On{track, pitch, sample, p});
  }
};

// Renders `seconds` of a project from the start, in callbacks of `block` frames (256 is the
// Brick Pro's).
std::vector<float> render(const twill::Project& p, float seconds, Recorder* rec = nullptr,
                          int block = 256) {
  twill::Engine e(16);
  e.set_observer(rec);
  e.submit(twill::build_snapshot(p, 16, 1));
  e.play();
  std::vector<float> out(size_t(seconds * kRate) * 2);
  for (size_t pos = 0; pos < out.size() / 2; pos += size_t(block)) {
    int n = int(std::min<size_t>(size_t(block), out.size() / 2 - pos));
    e.render(&out[pos * 2], n);
  }
  return out;
}

// The scheduler starts a note at the start of the 12-sample sub-block that contains its exact
// time, so the reported sample is at most 12 samples early.
bool near_exact(uint64_t sample, double exact) {
  return double(sample) <= exact + 1e-6 && double(sample) > exact - twill::Engine::kSubBlock;
}

// --- Tests --------------------------------------------------------------------------------

void test_timing_at_120() {
  twill::Project p = make_project();
  twill::Clip& c = p.clips[0];
  c.notes = {note_at(0), note_at(Q), note_at(2 * Q + Q / 2)};
  Recorder rec;
  render(p, 2.0f, &rec);
  CHECK(rec.ons.size() == 3);
  if (rec.ons.size() == 3) {
    CHECK(rec.ons[0].sample == 0);
    CHECK(rec.ons[1].sample == 24000);  // one beat at 120 BPM
    CHECK(rec.ons[2].sample == 60000);  // two and a half beats
  }
}

void test_timing_at_odd_tempo() {
  twill::Project p = make_project();
  p.tempo = 137.5f;
  p.clips[0].notes = {note_at(3 * Q), note_at(5 * Q + 7)};
  Recorder rec;
  render(p, 3.0f, &rec);
  CHECK(rec.ons.size() == 2);
  if (rec.ons.size() == 2) {
    double spb = 60.0 / 137.5 * kRate;  // samples per beat
    CHECK_MSG(near_exact(rec.ons[0].sample, 3 * spb), "got %llu, want ~%.1f",
              (unsigned long long)rec.ons[0].sample, 3 * spb);
    CHECK_MSG(near_exact(rec.ons[1].sample, (5 + 7.0 / Q) * spb), "got %llu, want ~%.1f",
              (unsigned long long)rec.ons[1].sample, (5 + 7.0 / Q) * spb);
  }
}

void test_loop_region() {
  twill::Project p = make_project();
  p.loop = true;
  p.loop_start = 0;
  p.loop_end = 4 * Q;  // one bar
  p.clips[0].notes = {note_at(0), note_at(3 * Q)};
  Recorder rec;
  render(p, 4.5f, &rec);  // two and a quarter bars
  std::vector<uint64_t> want = {0, 72000, 96000, 168000, 192000};
  CHECK(rec.ons.size() == want.size());
  for (size_t i = 0; i < std::min(want.size(), rec.ons.size()); ++i)
    CHECK_MSG(near_exact(rec.ons[i].sample, double(want[i])), "note %zu at %llu, want %llu", i,
              (unsigned long long)rec.ons[i].sample, (unsigned long long)want[i]);
}

// A track's timing plays its notes early or late, in ms (at 120 BPM, 50 ms is 2400 samples). Early,
// a note at the start point can't sound before Play, so it plays at once.
void test_track_timing() {
  for (int ms : {-50, 50}) {
    twill::Project p = make_project();
    p.tracks[0].timing_ms = ms;
    p.clips[0].notes = {note_at(0), note_at(Q), note_at(2 * Q)};
    Recorder rec;
    render(p, 1.5f, &rec);
    const double d = ms * 48.0;
    std::vector<double> want = {std::max(0.0, d), 24000 + d, 48000 + d};
    CHECK_MSG(rec.ons.size() == want.size(), "%d ms: %zu notes", ms, rec.ons.size());
    for (size_t i = 0; i < std::min(want.size(), rec.ons.size()); ++i)
      CHECK_MSG(near_exact(rec.ons[i].sample, want[i]), "%d ms: note %zu at %llu, want %.0f", ms, i,
                (unsigned long long)rec.ons[i].sample, want[i]);
  }
}

// In a loop, an early track's first note comes ahead of the wrap, and a late track's last note
// after it. On the first pass a late track plays nothing from before the start.
void test_track_timing_in_loop() {
  {
    twill::Project p = make_project();
    p.loop = true;
    p.loop_start = 0;
    p.loop_end = 4 * Q;
    p.tracks[0].timing_ms = -50;
    p.clips[0].notes = {note_at(0), note_at(3 * Q)};
    Recorder rec;
    render(p, 4.5f, &rec);
    std::vector<double> want = {0, 69600, 93600, 165600, 189600};
    CHECK_MSG(rec.ons.size() == want.size(), "early: %zu notes", rec.ons.size());
    for (size_t i = 0; i < std::min(want.size(), rec.ons.size()); ++i)
      CHECK_MSG(near_exact(rec.ons[i].sample, want[i]), "early: note %zu at %llu, want %.0f", i,
                (unsigned long long)rec.ons[i].sample, want[i]);
  }
  {
    twill::Project p = make_project();
    p.loop = true;
    p.loop_start = 0;
    p.loop_end = 4 * Q;
    p.tracks[0].timing_ms = 50;
    p.clips[0].notes = {note_at(0, 60), note_at(4 * Q - Q / 16, 62, Q / 32)};  // 1500 samples before the end
    Recorder rec;
    render(p, 2.1f, &rec);
    std::vector<double> want = {2400, 96900, 98400};
    CHECK_MSG(rec.ons.size() == want.size(), "late: %zu notes", rec.ons.size());
    for (size_t i = 0; i < std::min(want.size(), rec.ons.size()); ++i)
      CHECK_MSG(near_exact(rec.ons[i].sample, want[i]), "late: note %zu at %llu, want %.0f", i,
                (unsigned long long)rec.ons[i].sample, want[i]);
    if (rec.ons.size() == 3) CHECK(rec.ons[1].pitch == 62);
  }
}

// Swing moves every second 16th later: at 66%, the off-beat of each pair of 16ths (one 16th is
// 6000 samples at 120 BPM) plays at 66% of the pair, 7920 samples in. On-beat steps stay put.
void test_swing() {
  twill::Project p = make_project();
  p.swing = 66;
  p.clips[0].notes = {note_at(0), note_at(Q / 4), note_at(Q / 2), note_at(3 * Q / 4)};
  Recorder rec;
  render(p, 0.6f, &rec);
  std::vector<double> want = {0, 7920, 12000, 19920};
  CHECK_MSG(rec.ons.size() == want.size(), "%zu notes", rec.ons.size());
  for (size_t i = 0; i < std::min(want.size(), rec.ons.size()); ++i)
    CHECK_MSG(near_exact(rec.ons[i].sample, want[i]), "note %zu at %llu, want %.0f", i,
              (unsigned long long)rec.ons[i].sample, want[i]);
  // On 8ths, the second 8th moves instead; the 16th inside the first 8th moves with the stretch.
  p.swing_grid = twill::SwingGrid::Eighths;
  rec.ons.clear();
  render(p, 0.6f, &rec);
  want = {0, 7920, 15840, 19920};
  CHECK_MSG(rec.ons.size() == want.size(), "8ths: %zu notes", rec.ons.size());
  for (size_t i = 0; i < std::min(want.size(), rec.ons.size()); ++i)
    CHECK_MSG(near_exact(rec.ons[i].sample, want[i]), "8ths: note %zu at %llu, want %.0f", i,
              (unsigned long long)rec.ons[i].sample, want[i]);
  // A track can play straight under a swung song, or swing on its own.
  p.swing_grid = twill::SwingGrid::Sixteenths;
  p.tracks[0].swing = twill::kSwingStraight;
  rec.ons.clear();
  render(p, 0.6f, &rec);
  CHECK(rec.ons.size() == 4 && near_exact(rec.ons[1].sample, 6000));
  p.swing = twill::kSwingStraight;
  p.tracks[0].swing = 75;
  rec.ons.clear();
  render(p, 0.6f, &rec);
  CHECK(rec.ons.size() == 4 && near_exact(rec.ons[1].sample, 9000));
}

// The warp and its inverse; a note's length is its swung end less its swung start.
void test_swing_ticks() {
  const twill::Tick u = Q / 4;
  for (int s : {50, 58, 66, 75})
    for (double t : {-1000.0, 0.0, 100.0, 239.0, 240.0, 300.0, 479.0, 480.0, 1234.5, 99999.0}) {
      const double w = twill::swing_tick(t, s, u);
      CHECK_MSG(std::fabs(twill::unswing_tick(w, s, u) - t) < 1e-6, "%d%% at %.1f", s, t);
    }
  CHECK(twill::swing_tick(2 * u, 66, u) == 2 * u);  // pairs start where they did
  CHECK(std::fabs(twill::swing_tick(u, 66, u) - 2 * u * 0.66) < 1e-9);
  // A 16th on the beat stretches to 66% of the pair; the off-beat 16th shrinks to 34%.
  CHECK(std::fabs(twill::swing_tick(u, 66, u) - twill::swing_tick(0, 66, u) - 316.8) < 1e-9);
  CHECK(std::fabs(twill::swing_tick(2 * u, 66, u) - twill::swing_tick(u, 66, u) - 163.2) < 1e-9);
}

// Time signatures: a bar is the top number of beats of the bottom note; anything else is kept to
// what Twill plays; the file keeps it; undo takes it back.
void test_time_signature() {
  twill::Project p = make_project();
  CHECK(p.bar_ticks() == 4 * Q && p.beat_ticks() == Q);
  p.set_time_signature(7, 8);
  CHECK(p.time_sig_num == 7 && p.time_sig_den == 8);
  CHECK(p.beat_ticks() == Q / 2 && p.bar_ticks() == 7 * Q / 2);
  CHECK(p.bar_at(7 * Q / 2) == 1 && p.bar_at(7 * Q / 2 - 1) == 0 && p.bar_start(2) == 7 * Q);
  CHECK(p.round_up_to_bar(1) == 7 * Q / 2 && p.round_up_to_bar(0) == 0);
  p.set_time_signature(0, 4);
  CHECK(p.time_sig_num == 1);
  p.set_time_signature(40, 16);
  CHECK(p.time_sig_num == twill::kTimeSigNumMax && p.time_sig_den == 16);
  p.set_time_signature(5, 5);
  CHECK(p.time_sig_den == 4);
  p.set_time_signature(5, 7);
  CHECK(p.time_sig_den == 8);
  p.set_time_signature(2, 1);
  CHECK(p.time_sig_den == 1 && p.bar_ticks() == 8 * Q);

  twill::Project song = make_project();
  song.set_time_signature(7, 8);
  std::vector<uint8_t> bytes = twill::save_project(song);
  twill::Project back;
  std::string err;
  CHECK(twill::load_project(bytes.data(), bytes.size(), back, err) && back.time_sig_num == 7 && back.time_sig_den == 8);
  // A file saying 0/3 (from elsewhere): a whole number of ticks to a bar all the same.
  twill::Project odd = make_project();
  odd.time_sig_num = 0;
  odd.time_sig_den = 3;
  bytes = twill::save_project(odd);
  CHECK(twill::load_project(bytes.data(), bytes.size(), back, err) && back.time_sig_num == 1 && back.time_sig_den == 4);

  twill::Project q = make_project();
  twill::EditHistory h(q);
  h.set_time_signature(5, 4);
  h.set_time_signature(6, 4);  // one step, as the tempo's are
  CHECK(q.time_sig_num == 6);
  h.undo();
  CHECK(q.time_sig_num == 4 && q.time_sig_den == 4);
  h.redo();
  CHECK(q.time_sig_num == 6);

  // Synced LFOs: a bar is the song's.
  CHECK(twill::lfo_sync_beats(2.0f / 6, 3.5f) == 3.5f && twill::lfo_sync_beats(0, 3.5f) == 14.0f);
  CHECK(twill::lfo_sync_beats(4.0f / 6, 3.5f) == 1.0f);  // 1/4 stays a quarter
}

// Swing in odd bars: its pairs start at each bar, so every bar's first beat stays put, and a bar's
// odd last step plays straight. In 4/4 nothing changes.
void test_swing_odd_bars() {
  const twill::Tick e = Q / 2, bar = 7 * e;  // 7/8, swung on eighths
  CHECK(twill::swing_tick(bar, 66, e, bar) == bar);
  CHECK(twill::swing_tick(2 * bar, 66, e, bar) == 2 * bar);
  CHECK(std::fabs(twill::swing_tick(e, 66, e, bar) - 2 * e * 0.66) < 1e-9);
  CHECK(std::fabs(twill::swing_tick(bar + e, 66, e, bar) - (bar + 2 * e * 0.66)) < 1e-9);
  CHECK(twill::swing_tick(6 * e + 100, 66, e, bar) == 6 * e + 100);  // the seventh eighth: straight
  for (double t : {0.0, 100.0, 479.0, 480.0, 2900.0, 3359.0, 3360.0, 3500.0, 9999.5})
    CHECK_MSG(std::fabs(twill::unswing_tick(twill::swing_tick(t, 66, e, bar), 66, e, bar) - t) < 1e-6, "at %.1f", t);
  for (double t : {0.0, 100.0, 240.0, 1234.5, 3840.0, 5000.0})
    CHECK(twill::swing_tick(t, 66, Q / 4, 4 * Q) == twill::swing_tick(t, 66, Q / 4));
}

// Swing in a loop: nothing is lost or played twice, even when the loop ends where a swung note
// would play (it plays at the end, before the wrap) or starts in the middle of a pair of 16ths.
void test_swing_in_loop() {
  for (twill::Tick ls : {twill::Tick(0), twill::Tick(Q / 8)})
    for (twill::Tick le : {4 * Q, 4 * Q - Q / 8}) {
      twill::Project p = make_project();
      p.loop = true;
      p.loop_start = ls;
      p.loop_end = le;
      p.swing = 75;
      for (int i = 0; i < 16; ++i) p.clips[0].notes.push_back(note_at(i * Q / 4, uint8_t(40 + i)));
      Recorder rec;
      render(p, 6.0f, &rec);
      // Which pass each note falls in: the first runs from 0 to the loop's end, the rest its length.
      const double first = double(le) / Q * 24000, pass = double(le - ls) / Q * 24000;
      const int passes = int((288000 - first) / pass);  // whole passes after the first
      std::vector<std::vector<int>> got(size_t(passes + 2));
      for (const auto& on : rec.ons) {
        const size_t k = on.sample < first ? 0 : 1 + size_t((on.sample - first) / pass);
        if (k < got.size()) got[k].push_back(on.pitch - 40);
      }
      for (int k = 0; k <= passes; ++k) {
        std::vector<int> want;
        for (int i = 0; i < 16; ++i)
          if (i * Q / 4 < le && (k == 0 || i * Q / 4 >= ls)) want.push_back(i);
        CHECK_MSG(got[size_t(k)] == want, "loop %lld-%lld, pass %d: %zu notes, want %zu", (long long)ls,
                  (long long)le, k, got[size_t(k)].size(), want.size());
      }
    }
}

void test_batch_note_boundaries() {
  auto p = make_project(1, 197, 0);
  p.tempo = 137;
  p.loop = true;
  p.loop_start = 43;
  p.loop_end = 731;
  p.tracks[0].arrangement = {{17, p.clips[0].id, 117, 679}};
  p.clips[0].notes = {note_at(0, 40), note_at(1, 42), note_at(93, 44), note_at(196, 46)};
  for (int mode : {0, 1, 2}) {
    p.tracks[0].swing = mode == 1 ? 62 : twill::kSwingStraight;
    p.tracks[0].timing_ms = mode == 2 ? -13 : 0;
    Recorder expected, actual;
    const auto reference = render(p, 1.0f, &expected, 251);
    CHECK(!expected.ons.empty());
    twill::Engine e(16);
    e.start_workers(2, nullptr, nullptr, true);
    e.set_observer(&actual);
    e.submit(twill::build_snapshot(p, 16, 1));
    e.play();
    std::vector<float> audio(reference.size());
    for (size_t pos = 0; pos < audio.size() / 2; pos += 1021)
      e.render(audio.data() + pos * 2, int(std::min<size_t>(1021, audio.size() / 2 - pos)));
    CHECK(audio == reference);
    CHECK(actual.ons.size() == expected.ons.size());
    for (size_t i = 0; i < std::min(actual.ons.size(), expected.ons.size()); ++i) {
      CHECK(actual.ons[i].sample == expected.ons[i].sample);
      CHECK(actual.ons[i].pitch == expected.ons[i].pitch);
    }
  }
}

void test_placement_loops_its_clip() {
  // A half-bar clip placed at bar 2 for two bars: plays four times.
  twill::Project p = make_project(1, 2 * Q, 0);
  p.tracks[0].arrangement = {twill::Placement{4 * Q, p.clips[0].id, 0, 8 * Q}};
  p.clips[0].notes = {note_at(0, 48)};
  Recorder rec;
  render(p, 7.0f, &rec);
  CHECK(rec.ons.size() == 4);
  for (size_t i = 0; i < rec.ons.size(); ++i)
    CHECK(near_exact(rec.ons[i].sample, 96000.0 + i * 48000.0));
}

void test_placement_offset() {
  // Starting one beat into the clip skips the note on beat 1.
  twill::Project p = make_project(1, 4 * Q, 0);
  p.tracks[0].arrangement = {twill::Placement{0, p.clips[0].id, Q, 3 * Q}};
  p.clips[0].notes = {note_at(0, 60), note_at(2 * Q, 62)};
  Recorder rec;
  render(p, 2.0f, &rec);
  CHECK(rec.ons.size() == 1);
  if (!rec.ons.empty()) {
    CHECK(rec.ons[0].pitch == 62);
    CHECK(near_exact(rec.ons[0].sample, 24000));
  }
}

void test_probability() {
  twill::Project p = make_project(3, 100 * (Q / 4), 100 * (Q / 4));
  for (int t = 0; t < 3; ++t)
    for (int i = 0; i < 100; ++i) {
      twill::Note n = note_at(i * (Q / 4), uint8_t(60 + t), Q / 8);
      n.probability = t == 0 ? 0 : t == 1 ? 100 : 50;
      p.clips[size_t(t)].notes.push_back(n);
    }
  Recorder rec;
  render(p, 13.0f, &rec);
  int count[3] = {};
  for (auto& on : rec.ons) ++count[on.track];
  CHECK(count[0] == 0);
  CHECK(count[1] == 100);
  CHECK_MSG(count[2] > 30 && count[2] < 70, "50%% notes played %d of 100", count[2]);
}

void test_parameter_locks() {
  twill::Project p = make_project();
  p.tracks[0].macro.timbre = 0.25f;
  twill::Note locked = note_at(0);
  locked.set_lock(twill::kParamTimbre, 0.9f);
  locked.set_lock(twill::kParamEngine, 13);
  p.clips[0].notes = {locked, note_at(Q)};
  Recorder rec;
  render(p, 1.0f, &rec);
  CHECK(rec.ons.size() == 2);
  if (rec.ons.size() == 2) {
    CHECK(rec.ons[0].params.timbre == 0.9f);
    CHECK(rec.ons[0].params.engine == 13);
    CHECK(rec.ons[1].params.timbre == 0.25f);  // the lock belongs to its note only
    CHECK(rec.ons[1].params.engine == p.tracks[0].macro.engine);
  }
}

void test_mute_and_solo() {
  twill::Project p = make_project(3);
  for (int t = 0; t < 3; ++t) p.clips[size_t(t)].notes = {note_at(0, uint8_t(60 + t))};
  p.tracks[0].mute = true;
  Recorder rec;
  render(p, 0.5f, &rec);
  CHECK(rec.ons.size() == 2);
  p.tracks[0].mute = false;
  p.tracks[2].solo = true;
  Recorder rec2;
  render(p, 0.5f, &rec2);
  CHECK(rec2.ons.size() == 1 && rec2.ons[0].track == 2);
}

void test_track_limit() {
  // A device that plays two tracks keeps the third in the project but doesn't play it.
  twill::Project p = make_project(3);
  for (int t = 0; t < 3; ++t) p.clips[size_t(t)].notes = {note_at(0)};
  auto snap = twill::build_snapshot(p, 2, 1);
  CHECK(snap->tracks.size() == 2);
  CHECK(p.tracks.size() == 3);
}

void test_sound_is_produced() {
  twill::Project p = make_project();
  p.clips[0].notes = {note_at(0, 48, Q)};
  std::vector<float> out = render(p, 1.0f);
  float peak = 0;
  for (float s : out) peak = std::max(peak, std::fabs(s));
  CHECK_MSG(peak > 0.05f, "peak %.4f", peak);
  CHECK(peak <= 1.0f);
}

double tone_level(const std::vector<float>& out, double hz, int from, int frames) {
  double re = 0, im = 0;
  for (int i = 0; i < frames; ++i) {
    const double angle = 2 * M_PI * hz * i / kRate;
    re += out[size_t(2 * (from + i))] * std::cos(angle);
    im += out[size_t(2 * (from + i))] * std::sin(angle);
  }
  return 2 * std::sqrt(re * re + im * im) / frames;
}

twill::Project wave_project(twill::WaveShape shape) {
  twill::Project p = make_project();
  p.tracks[0].instrument = twill::InstrumentType::Wave;
  p.tracks[0].wave = shape;
  p.tracks[0].tone.release = 0;
  return p;
}

void test_wave_harmonics() {
  struct Case {
    twill::WaveShape shape;
    double second, third;
  };
  for (const Case& k : {Case{twill::WaveShape::Sine, 0, 0}, Case{twill::WaveShape::Triangle, 0, 1.0 / 9},
                        Case{twill::WaveShape::Saw, 1.0 / 2, 1.0 / 3}, Case{twill::WaveShape::Square, 0, 1.0 / 3}}) {
    twill::Project p = wave_project(k.shape);
    p.clips[0].notes = {note_at(0, 57, 2 * Q)};
    const std::vector<float> out = render(p, 1.5f);
    const double first = tone_level(out, 220, 12000, 24000);
    const double second = tone_level(out, 440, 12000, 24000) / first;
    const double third = tone_level(out, 660, 12000, 24000) / first;
    CHECK_MSG(first > 0.05, "shape %d: fundamental %.4f", int(k.shape), first);
    CHECK_MSG(std::fabs(second - k.second) < 0.02 && std::fabs(third - k.third) < 0.02,
              "shape %d: harmonics %.3f, %.3f", int(k.shape), second, third);
    CHECK(std::all_of(out.end() - 9600, out.end(), [](float s) { return std::fabs(s) < 1e-4f; }));
  }
}

void test_wave_aliasing() {
  for (twill::WaveShape shape : {twill::WaveShape::Saw, twill::WaveShape::Square}) {
    twill::Project p = wave_project(shape);
    p.clips[0].notes = {note_at(0, 93, 2 * Q)};
    const std::vector<float> out = render(p, 1.0f);
    const double folded = tone_level(out, 48000 - 15 * 1760.0, 12000, 24000);
    const double unfiltered = tone_level(out, 1760, 12000, 24000) / 15;
    CHECK_MSG(folded < 0.5 * unfiltered, "shape %d: folded %.5f of %.5f", int(shape), folded, unfiltered);
  }
}

void test_wave_legato() {
  twill::Project p = wave_project(twill::WaveShape::Sine);
  p.tracks[0].tone.attack = 0.45f;
  p.clips[0].notes = {note_at(0, 57, Q), note_at(Q, 69, 2 * Q)};
  auto dip = [&](int voices) {
    p.tracks[0].voices = voices;
    const std::vector<float> out = render(p, 1.5f);
    CHECK(tone_level(out, 440, 36000, 24000) > 10 * tone_level(out, 220, 36000, 24000));
    auto peak = [&](int from) {
      float loudest = 0;
      for (int i = from; i < from + 480; ++i) loudest = std::max(loudest, std::fabs(out[size_t(2 * i)]));
      return loudest;
    };
    return peak(24240) / peak(23000);
  };
  CHECK_MSG(dip(1) < 0.8, "retriggered %.3f", dip(1));
  CHECK_MSG(dip(0) > 0.95, "legato %.3f", dip(0));
}

void test_wave_is_saved() {
  for (twill::WaveShape shape : {twill::WaveShape::Sine, twill::WaveShape::Square}) {
    twill::Project p = make_project(2);
    p.tracks[1].instrument = twill::InstrumentType::Wave;
    p.tracks[1].wave = shape;
    twill::Project loaded;
    twill::Track sound;
    std::string err;
    const std::vector<uint8_t> song = twill::save_project(p), preset = twill::save_sound(p.tracks[1], "Lead");
    CHECK(twill::load_project(song.data(), song.size(), loaded, err) && loaded == p);
    CHECK(twill::load_sound(preset.data(), preset.size(), sound, err));
    CHECK(sound.instrument == twill::InstrumentType::Wave && sound.wave == shape);
  }
}

twill::Project rich_project() {
  twill::Project p = make_project(2, 8 * Q, 16 * Q);
  p.name = "Round trip";
  p.tempo = 97.25f;
  p.loop = true;
  p.loop_start = 2 * Q;
  p.loop_end = 14 * Q;
  p.tracks[0].macro.engine = 14;
  p.tracks[0].macro.timbre = 0.33f;
  p.tracks[0].macro.output = twill::MacroOutput::Mix;
  p.tracks[0].voices = 4;
  p.tracks[0].pan = -0.4f;
  p.tracks[0].timing_ms = -37;
  p.tracks[0].swing = 61;
  p.swing = 57;
  p.swing_grid = twill::SwingGrid::Eighths;
  p.mix.reverb_lofi = true;
  p.mix.delay_width = 0.25f;
  p.tracks[1].mute = true;
  p.tracks[1].colour = 3;
  p.key = 7;
  p.scale = twill::ScaleType::Dorian;
  p.tracks[1].instrument = twill::InstrumentType::Sampler;
  p.tracks[1].sampler.mode = twill::SamplerMode::Kit;
  p.tracks[1].sampler.sample = "samples/loop.wav";
  p.tracks[1].sampler.loop = twill::LoopMode::PingPong;
  p.tracks[1].sampler.slice_transients = true;
  p.tracks[1].sampler.kit[3] = twill::KitSlot{"/abs/snare.aif", -2, 0.5f, 0.25f, 2, 0.4f};
  p.tracks[1].tone.filter = twill::FilterType::BandPass;
  p.tracks[1].tone.cutoff = 0.4f;
  p.tracks[0].send_reverb = 0.6f;
  p.mix.reverb_size = 0.9f;
  p.midi_clock = twill::MidiClock::Send;
  p.tracks[1].midi_channel = 9;
  p.tracks[1].midi_cc[0] = 11;
  p.tracks[1].midi_cc[1] = 71;
  p.mix.eq_high = -0.25f;
  p.mix.comp_threshold = 0.5f;
  p.mix.comp_ratio = 0.7f;
  p.mix.comp_release = 0.2f;
  twill::Lane lane;
  lane.param = twill::kParamCutoff;
  lane.set_point(0, 0.2f);
  lane.set_point(4 * Q, 0.9f);
  p.clips[0].lanes.push_back(lane);
  p.tracks[0].mods[1] = twill::Modulator{twill::ModType::Lfo, twill::kParamTimbre, -0.3f, twill::LfoShape::Square, 0.7f, true, 0.1f, 0.2f, false};
  twill::Note n = note_at(Q / 3, 67, Q * 2);
  n.velocity = 90;
  n.probability = 75;
  n.glide = true;
  n.set_lock(twill::kParamMorph, 0.125f);
  p.tracks[0].macro.arp_rate = twill::ArpRate::ThirtySecond;
  p.tracks[1].sampler.preset = "Libraries/Piano/Piano.dspreset";
  p.tracks[0].tone.filter = twill::FilterType::LowHighPass;
  p.tracks[0].tone.cutoff = 0.7f;
  p.tracks[0].tone.hp_cutoff = 0.3f;
  twill::EditHistory h(p);
  h.add_note(p.clips[0].id, n);
  h.add_note(p.clips[1].id, note_at(Q, 40));
  p.tracks[1].arrangement.push_back(twill::Placement{8 * Q, p.clips[1].id, Q, 4 * Q});
  return p;
}

void test_file_round_trip() {
  twill::Project p = rich_project();
  std::vector<uint8_t> bytes = twill::save_project(p);
  twill::Project q;
  std::string err;
  CHECK(twill::load_project(bytes.data(), bytes.size(), q, err));
  CHECK_MSG(q == p, "loaded project differs (%s)", err.c_str());
  // Saved before the app was renamed: the old tag, the same format.
  CHECK(bytes.size() > 4 && std::memcmp(bytes.data(), "TWIL", 4) == 0);
  std::memcpy(bytes.data(), "FLUO", 4);
  twill::Project old;
  CHECK(twill::load_project(bytes.data(), bytes.size(), old, err) && old == p);
}

void test_file_skips_unknown_data() {
  // A file from a "newer version": an unknown chunk, and extra fields at the end of PROJ.
  twill::Project p = rich_project();
  std::vector<uint8_t> bytes = twill::save_project(p);
  // Find PROJ, grow it by 6 bytes of future fields.
  size_t proj = 8;
  CHECK(std::memcmp(&bytes[proj], "PROJ", 4) == 0);
  uint32_t len;
  std::memcpy(&len, &bytes[proj + 4], 4);
  const uint8_t extra[6] = {1, 2, 3, 4, 5, 6};
  bytes.insert(bytes.begin() + long(proj + 8 + len), extra, extra + 6);
  len += 6;
  std::memcpy(&bytes[proj + 4], &len, 4);
  const uint8_t chunk[] = {'Z', 'Z', 'Z', 'Z', 3, 0, 0, 0, 9, 9, 9};
  bytes.insert(bytes.end(), chunk, chunk + sizeof chunk);

  twill::Project q;
  std::string err;
  CHECK_MSG(twill::load_project(bytes.data(), bytes.size(), q, err), "%s", err.c_str());
  CHECK(q == p);
}

void test_file_rejects_damage() {
  twill::Project p = rich_project();
  std::vector<uint8_t> bytes = twill::save_project(p);
  twill::Project q;
  std::string err;
  CHECK(!twill::load_project(bytes.data(), bytes.size() / 2, q, err));  // truncated
  std::vector<uint8_t> junk(200, 0x5a);
  CHECK(!twill::load_project(junk.data(), junk.size(), q, err));
  bytes[4] = 99;  // a format version from the future
  CHECK(!twill::load_project(bytes.data(), bytes.size(), q, err));
}

void test_undo_redo() {
  twill::Project p = make_project();
  twill::EditHistory h(p);
  const twill::Project empty = p;
  uint32_t clip = p.clips[0].id;

  uint32_t id = h.add_note(clip, note_at(0, 60));
  CHECK(id != 0 && p.clips[0].notes.size() == 1);
  twill::Note moved = *p.clips[0].find(id);
  moved.start = Q;
  moved.pitch = 64;
  CHECK(h.change_note(clip, moved));
  for (float v : {0.1f, 0.2f, 0.3f}) h.set_track_param(0, twill::kParamTimbre, v);  // one step
  const twill::Project edited = p;

  CHECK(h.undo());  // the three timbre changes
  CHECK(p.tracks[0].macro.timbre == empty.tracks[0].macro.timbre);
  CHECK(h.undo());  // the move
  CHECK(p.clips[0].notes[0].start == 0 && p.clips[0].notes[0].pitch == 60);
  CHECK(h.undo());  // the add
  CHECK(p.clips[0].notes.empty());
  CHECK(!h.undo());
  while (h.redo()) {
  }
  CHECK(p == edited);

  // A group undoes as one step.
  h.begin_group();
  h.add_note(clip, note_at(2 * Q, 67));
  h.add_note(clip, note_at(3 * Q, 69));
  h.end_group();
  CHECK(p.clips[0].notes.size() == 3);
  CHECK(h.undo());
  // Same notes and tracks. (The clip's next note id stays advanced: ids are never reused.)
  CHECK(p.clips[0].notes == edited.clips[0].notes && p.tracks == edited.tracks);
}

void test_snapshot_handoff_under_load() {
  // The UI thread edits and submits snapshots as fast as it can while the audio thread renders.
#ifdef __EMSCRIPTEN__
  return;  // the web build has one thread, so there is no hand-off to race
#endif
  twill::Project p = make_project();
  twill::EditHistory h(p);
  twill::Engine e(16);
  e.submit(twill::build_snapshot(p, 16, h.revision()));
  e.play();
  std::atomic<bool> run{true};
  std::thread audio([&] {
    std::vector<float> buf(512);
    while (run.load()) e.render(buf.data(), 256);
  });
  for (int i = 0; i < 3000; ++i) {
    h.add_note(p.clips[0].id, note_at(Tick((i * 37) % (16 * Q)), uint8_t(48 + i % 24), Q / 8));
    if (i % 3 == 0) h.undo();
    e.submit(twill::build_snapshot(p, 16, h.revision()));
  }
  // Wait for the audio thread to pick up the last one.
  for (int i = 0; i < 2000 && e.playing_revision() != h.revision(); ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  CHECK(e.playing_revision() == h.revision());
  run.store(false);
  audio.join();
  e.collect_garbage();
}

twill::Project golden_project();

void test_same_output_at_any_block_size() {
  // Devices call back with different block sizes; the music must not depend on it.
  std::vector<float> a = render(golden_project(), 2.0f, nullptr, 256);
  for (int block : {1, 7, 441, 1024}) {
    std::vector<float> b = render(golden_project(), 2.0f, nullptr, block);
    CHECK_MSG(a == b, "block size %d renders differently", block);
  }
}

// The fixture for golden renders: a bass line, chords with locks, and a gliding lead.
twill::Project golden_project() {
  twill::Project p = make_project(3, 8 * Q, 16 * Q);
  p.tempo = 126;
  p.tracks[0].macro.engine = 8;  // virtual analog bass
  p.tracks[0].macro.decay = 0.4f;
  p.tracks[1].macro.engine = 13;  // wavetable chords
  p.tracks[1].voices = 3;
  p.tracks[1].level = 0.5f;
  p.tracks[1].pan = 0.3f;
  p.tracks[2].macro.engine = 11;  // formant lead
  p.tracks[2].pan = -0.3f;
  const uint8_t bass[] = {36, 36, 43, 36, 39, 36, 41, 43};
  for (int i = 0; i < 8; ++i) p.clips[0].notes.push_back(note_at(i * Q, bass[i], Q / 2));
  for (int bar = 0; bar < 2; ++bar)
    for (uint8_t pitch : {60, 63, 67}) {
      twill::Note n = note_at(bar * 4 * Q, uint8_t(pitch + bar * 5), 3 * Q);
      if (bar == 1) n.set_lock(twill::kParamTimbre, 0.8f);
      p.clips[1].notes.push_back(n);
    }
  const uint8_t lead[] = {72, 75, 79, 77};
  for (int i = 0; i < 4; ++i) {
    twill::Note n = note_at(i * 2 * Q, lead[i], 2 * Q);
    n.glide = i > 0;
    p.clips[2].notes.push_back(n);
  }
  for (twill::Clip& c : p.clips) {
    uint32_t id = 1;
    for (twill::Note& n : c.notes) n.id = id++;
    c.next_note_id = id;
    c.sort();
  }
  return p;
}

bool write_wav(const std::string& path, const std::vector<float>& stereo) {
  FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return false;
  auto u32 = [&](uint32_t v) { std::fwrite(&v, 4, 1, f); };
  auto u16 = [&](uint16_t v) { std::fwrite(&v, 2, 1, f); };
  uint32_t bytes = uint32_t(stereo.size() * 2);
  std::fwrite("RIFF", 1, 4, f); u32(36 + bytes); std::fwrite("WAVEfmt ", 1, 8, f);
  u32(16); u16(1); u16(2); u32(kRate); u32(kRate * 4); u16(4); u16(16);
  std::fwrite("data", 1, 4, f); u32(bytes);
  for (float s : stereo) u16(uint16_t(int16_t(std::lround(std::max(-1.0f, std::min(1.0f, s)) * 32767))));
  return std::fclose(f) == 0;
}

bool read_wav(const std::string& path, std::vector<float>& stereo) {
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return false;
  std::vector<uint8_t> d;
  uint8_t buf[65536];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) d.insert(d.end(), buf, buf + n);
  std::fclose(f);
  if (d.size() < 44) return false;
  stereo.resize((d.size() - 44) / 2);
  for (size_t i = 0; i < stereo.size(); ++i) {
    int16_t v;
    std::memcpy(&v, &d[44 + 2 * i], 2);
    stereo[i] = v / 32767.0f;
  }
  return true;
}

// Four touching notes on a one-voice macro track (each ends where the next begins). Returns the
// loudness just after the 2nd, 3rd and 4th notes begin, relative to just before.
std::vector<double> touching_note_jumps(int voices, int amp_mode, float attack,
                                        const twill::Modulator* mod = nullptr) {
  twill::Project p;
  p.tempo = 112;
  twill::Track t;
  t.macro.engine = 11;
  t.voices = voices;
  t.level = 1;
  t.tone.amp_mode = amp_mode;
  t.tone.attack = attack;
  if (mod) {  // an envelope on a low cutoff: each restart is a bright, loud burst
    t.tone.filter = twill::FilterType::LowPass;
    t.tone.cutoff = 0.15f;
    t.mods[0] = *mod;
  }
  p.tracks.push_back(t);
  const Tick S = twill::kTicksPerQuarter / 4;
  twill::Clip& c = p.add_clip(0, 16 * S);
  const int pitches[4] = {67, 70, 74, 77};
  for (int i = 0; i < 4; ++i) {
    twill::Note n;
    n.id = c.next_note_id++;
    n.start = i * 4 * S;
    n.length = 4 * S;
    n.pitch = uint8_t(pitches[i]);
    c.notes.push_back(n);
  }
  p.tracks[0].arrangement.push_back(twill::Placement{0, c.id, 0, 16 * S});
  twill::Engine e(16);
  e.submit(twill::build_snapshot(p, 8, 1));
  e.play();
  std::vector<float> out(2 * 96000);
  for (size_t pos = 0; pos < out.size() / 2; pos += 256) e.render(&out[pos * 2], 256);
  auto rms = [&](long from, int len) {
    double sum = 0;
    for (int i = 0; i < len; ++i) sum += double(out[2 * size_t(from + i)]) * out[2 * size_t(from + i)];
    return std::sqrt(sum / len);
  };
  const double samples_per_s = 60.0 / 112 / 4 * 48000;
  std::vector<double> jumps;
  for (int b = 1; b < 4; ++b) {
    const long at = long(b * 4 * samples_per_s);
    jumps.push_back(rms(at + 480, 480) / std::max(1e-9, rms(at - 960, 480)));
  }
  return jumps;
}

void test_touching_notes_retrigger_unless_legato() {
  // The low-pass gate rings down through each note; every new note strikes it again.
  for (double j : touching_note_jumps(1, 0, 0)) CHECK(j > 3);
  // Legato: no new strike, the ringing just carries on.
  for (double j : touching_note_jumps(0, 0, 0)) CHECK(j < 1.5);
  // ADSR with a slow attack (63 ms): each note starts quiet again, 10-20 ms in.
  for (double j : touching_note_jumps(1, 1, 0.45f)) CHECK(j < 0.8);
  for (double j : touching_note_jumps(0, 1, 0.45f)) CHECK(j > 0.8);
}

// Low + high-pass: a band between the two cutoffs passes, both sides are cut, and with the cutoffs
// at their ends it is flat. A sine's level after the filter, at each frequency.
void test_low_high_pass_filter() {
  auto gain = [](float lp, float hp, double hz) {
    twill::ToneSettings t;
    t.filter = twill::FilterType::LowHighPass;
    t.cutoff = lp;
    t.hp_cutoff = hp;
    t.resonance = 1;  // not used in this mode
    twill::ToneStage st;
    st.reset();
    st.set(t, 48000);
    const int n = 48000;
    std::vector<float> l(n), r(n);
    for (int i = 0; i < n; ++i) l[i] = r[i] = float(std::sin(2 * M_PI * hz * i / 48000));
    st.process(l.data(), r.data(), n);
    double peak = 0;
    for (int i = n / 2; i < n; ++i) peak = std::max(peak, double(std::fabs(l[i])));
    return peak;
  };
  // 0-1 to 20 Hz - 20 kHz: 0.3 is about 159 Hz, 0.7 about 2.5 kHz.
  CHECK_MSG(gain(0.7f, 0.3f, 630) > 0.8, "band: %.3f", gain(0.7f, 0.3f, 630));
  CHECK_MSG(gain(0.7f, 0.3f, 40) < 0.1, "below: %.3f", gain(0.7f, 0.3f, 40));
  CHECK_MSG(gain(0.7f, 0.3f, 10000) < 0.1, "above: %.3f", gain(0.7f, 0.3f, 10000));
  // Wide open: flat from 100 Hz to 5 kHz (no resonant peak either).
  for (double hz : {100.0, 1000.0, 5000.0})
    CHECK_MSG(std::fabs(gain(1, 0, hz) - 1) < 0.05, "open at %.0f Hz: %.3f", hz, gain(1, 0, hz));
}

void test_filter_coefficients_apply() {
  twill::ToneSettings a;
  a.filter = twill::FilterType::LowPass;
  a.cutoff = 0.35f;
  a.resonance = 0.25f;
  a.drive = 0.2f;
  twill::ToneSettings b = a;
  b.cutoff = 0.7f;
  b.resonance = 0.6f;
  twill::ToneStage direct, cached;
  direct.reset();
  cached.reset();
  auto fill = [](std::vector<float>& l, std::vector<float>& r) {
    for (size_t i = 0; i < l.size(); ++i) l[i] = r[i] = float(std::sin(0.07 * double(i) + 0.3));
  };
  auto process = [&](const twill::ToneSettings& t) {
    direct.set(t, 48000);
    cached.apply(twill::compute_tone_filter(t, 48000), t);
    std::vector<float> dl(48), dr(48), cl(48), cr(48);
    fill(dl, dr);
    cl = dl;
    cr = dr;
    direct.process(dl.data(), dr.data(), 48);
    cached.process(cl.data(), cr.data(), 48);
    CHECK(dl == cl);
    CHECK(dr == cr);
  };
  process(a);
  process(b);
  a.filter = twill::FilterType::LowHighPass;
  a.hp_cutoff = 0.45f;
  process(a);
  b = a;
  b.hp_cutoff = 0.8f;
  process(b);
}

void test_legato_keeps_modulators() {
  // An envelope modulator opening the filter: it restarts with every struck note, but a legato
  // note carries it on, like the amp envelope.
  twill::Modulator env;
  env.type = twill::ModType::Envelope;
  env.dest = twill::kParamCutoff;
  env.depth = 0.8f;
  env.decay = 0.45f;  // about 60 ms
  for (double j : touching_note_jumps(1, 1, 0, &env)) CHECK_MSG(j > 2, "struck: %.2f", j);
  for (double j : touching_note_jumps(0, 1, 0, &env)) CHECK_MSG(j < 1.4, "legato: %.2f", j);
}

// Out of voices: a chord bigger than the engine's voice pool cuts held notes off, and says so. So
// does a synth chord bigger than the synth voices (a pool of 8 with 2 for the macro oscillator).
void test_voices_stolen_counted() {
  for (int pool : {8, 2, -2}) {
    twill::Project p;
    twill::Track t;
    t.voices = 4;
    t.level = 1;
    p.tracks.push_back(t);
    twill::Clip& c = p.add_clip(0, 4 * Q);
    for (int i = 0; i < 4; ++i) {
      twill::Note n;
      n.id = c.next_note_id++;
      n.start = 0;
      n.length = 4 * Q;
      n.pitch = uint8_t(60 + 4 * i);
      c.notes.push_back(n);
    }
    p.tracks[0].arrangement.push_back(twill::Placement{0, c.id, 0, 4 * Q});
    twill::Engine e(pool < 0 ? 8 : pool, pool < 0 ? -pool : 0);
    e.submit(twill::build_snapshot(p, 8, 1));
    e.play();
    std::vector<float> buf(512);
    for (int b = 0; b < 20; ++b) e.render(buf.data(), 256);
    CHECK(pool == 8 ? e.voices_stolen() == 0 : e.voices_stolen() == 2);
    CHECK_MSG(e.active_voices() == (pool == 8 ? 4 : 2), "pool %d: %d voices", pool, e.active_voices());
  }
}

// The master compressor at -20 dB, 4:1 (7.5 dB makeup): off leaves the signal alone; a steady
// -6 dB tone settles at -9 dB; one below the threshold just gets the makeup.
void test_master_compressor() {
  auto level_db = [](float amplitude, float threshold, float ratio) {
    twill::Effects fx;
    twill::MixSettings m;
    m.comp_threshold = threshold;
    m.comp_ratio = ratio;
    std::vector<float> buf(2 * 256);
    float peak = 0;
    for (int b = 0; b < 200; ++b) {  // about a second of a 375 Hz sine
      for (int i = 0; i < 256; ++i)
        buf[size_t(2 * i)] = buf[size_t(2 * i + 1)] = amplitude * std::sin(6.2831853f * float((b * 256 + i) % 128) / 128);
      fx.master_compressor(m, buf.data(), 256);
      if (b >= 190)
        for (float x : buf) peak = std::max(peak, std::fabs(x));
    }
    return 20 * std::log10(peak);
  };
  const float loud = std::pow(10.0f, -6.0f / 20), quiet = std::pow(10.0f, -30.0f / 20);
  const float ratio4 = (4.0f - 1.5f) / 8.5f;
  CHECK(std::fabs(level_db(loud, 0, ratio4) - -6) < 0.01f);  // off
  const float on = level_db(loud, 0.5f, ratio4);
  CHECK_MSG(std::fabs(on - -9) < 0.5f, "compressed to %.2f dB", on);
  const float under = level_db(quiet, 0.5f, ratio4);
  CHECK_MSG(std::fabs(under - (-30 + 7.5f)) < 0.3f, "under the threshold: %.2f dB", under);
}

void test_master_compressor_follows_settings() {
  twill::MixSettings before;
  before.comp_threshold = 0.3f;
  before.comp_ratio = 0.2f;
  before.comp_release = 0.2f;
  twill::MixSettings threshold = before, ratio = before, release = before;
  threshold.comp_threshold = 0.8f;
  ratio.comp_ratio = 0.9f;
  release.comp_release = 0.7f;
  auto burst = [](twill::Effects& fx, const twill::MixSettings& m) {
    std::vector<float> samples(2 * 9601);
    for (int i = 0; i < 9601; ++i)
      samples[size_t(2 * i)] = samples[size_t(2 * i + 1)] = (i < 2400 ? 0.9f : 0.05f) * std::sin(float(i) * 0.05f);
    for (int at = 0; at < 9601; at += 35)
      fx.master_compressor(m, samples.data() + 2 * at, std::min(35, 9601 - at));
    return samples;
  };
  twill::Effects unchanged;
  const std::vector<float> old = burst(unchanged, before);
  for (const twill::MixSettings& after : {threshold, ratio, release}) {
    twill::Effects used, fresh;
    std::vector<float> silence(2 * 64);
    used.master_compressor(before, silence.data(), 64);
    const std::vector<float> expected = burst(fresh, after);
    CHECK(expected != old);
    CHECK(burst(used, after) == expected);
  }
}

// The master limiter: quiet audio passes untouched (only delayed); loud audio never goes over
// the ceiling; off, it's a soft clip.
void test_master_limiter() {
  const int n = 48000;
  std::vector<float> in(size_t(2 * n));
  for (int i = 0; i < n; ++i) {
    const float amp = i < n / 2 ? 0.5f : 3.0f;  // half a second quiet, then far too loud
    in[size_t(2 * i)] = in[size_t(2 * i + 1)] = amp * std::sin(6.2831853f * 220 * i / kRate);
  }
  for (bool on : {true, false}) {
    twill::Effects fx;
    twill::MixSettings m;
    m.limiter = on;
    std::vector<float> out = in;
    for (int pos = 0; pos < n; pos += 100) fx.master_out(m, &out[size_t(2 * pos)], std::min(100, n - pos));
    const int d = twill::Effects::kLimiterDelay;
    float quiet_err = 0, loud_peak = 0;
    for (int i = d; i < n / 2; ++i)
      quiet_err = std::max(quiet_err, std::fabs(out[size_t(2 * i)] - (on ? in[size_t(2 * (i - d))] : std::tanh(in[size_t(2 * (i - d))]))));
    for (int i = n / 2 + d; i < n; ++i) loud_peak = std::max(loud_peak, std::fabs(out[size_t(2 * i)]));
    CHECK_MSG(quiet_err < 1e-6f, "limiter %s: quiet audio changed by %g", on ? "on" : "off", quiet_err);
    if (on) CHECK_MSG(loud_peak <= 0.9661f && loud_peak > 0.9f, "limited peak %.4f", loud_peak);
    else CHECK_MSG(loud_peak > 0.99f, "soft-clipped peak %.4f", loud_peak);
  }
}

void test_golden_render() {
  std::vector<float> out = render(golden_project(), 4.0f);
  std::string path = g_golden_dir + "/m2-three-tracks.wav";
  if (g_update_golden) {
    CHECK(write_wav(path, out));
    std::printf("    wrote %s\n", path.c_str());
    return;
  }
  std::vector<float> ref;
  CHECK_MSG(read_wav(path, ref), "can't read %s (run with --update-golden to make it)", path.c_str());
  if (ref.size() != out.size()) {
    CHECK_MSG(false, "length %zu, golden %zu", out.size(), ref.size());
    return;
  }
  // Compare at the golden file's 16-bit resolution. On the machine that made it the match is
  // exact; elsewhere, within -40 dB leaves room for floating-point differences between compilers
  // and CPUs, while any change in timing, pitch or level fails.
  size_t identical = 0;
  double diff = 0, energy = 0;
  for (size_t i = 0; i < out.size(); ++i) {
    float q = std::lround(std::max(-1.0f, std::min(1.0f, out[i])) * 32767) / 32767.0f;
    identical += q == ref[i];
    double d = q - ref[i];
    diff += d * d;
    energy += double(ref[i]) * ref[i];
  }
  double db = 10 * std::log10((diff + 1e-20) / (energy + 1e-20));
  if (identical == out.size()) std::printf("    identical to golden\n");
  else std::printf("    difference from golden: %.1f dB (%zu of %zu samples differ)\n", db, out.size() - identical, out.size());
  CHECK_MSG(db < -40, "%.1f dB", db);
}

// --- Sampler ----------------------------------------------------------------------------------

// A one-second test sample: a 440 Hz sine on the left, silence on the right, 44.1 kHz mono-or-stereo.
std::vector<uint8_t> sine_wav(int rate, int channels, float seconds = 1.0f) {
  const int frames = int(rate * seconds);
  std::vector<float> st(size_t(frames) * 2);
  for (int i = 0; i < frames; ++i) st[size_t(2 * i)] = st[size_t(2 * i + 1)] = 0.5f * std::sin(6.2831853f * 440 * i / rate);
  std::vector<uint8_t> wav = twill::encode_wav16(st.data(), frames, rate);
  if (channels == 1) {  // rewrite as mono: header fields and every other sample
    std::vector<uint8_t> mono(wav.begin(), wav.begin() + 44);
    auto put16 = [&](size_t at, uint16_t v) { mono[at] = uint8_t(v); mono[at + 1] = uint8_t(v >> 8); };
    auto put32 = [&](size_t at, uint32_t v) { for (int k = 0; k < 4; ++k) mono[at + size_t(k)] = uint8_t(v >> (8 * k)); };
    put16(22, 1);
    put32(28, uint32_t(rate * 2));
    put16(32, 2);
    put32(40, uint32_t(frames * 2));
    put32(4, uint32_t(36 + frames * 2));
    for (int i = 0; i < frames; ++i) mono.insert(mono.end(), wav.begin() + 44 + 4 * i, wav.begin() + 46 + 4 * i);
    return mono;
  }
  return wav;
}

void test_sample_decode_and_resample() {
  std::string err;
  std::vector<uint8_t> w48 = sine_wav(48000, 2), w44 = sine_wav(44100, 1);
  auto a = twill::decode_sample(w48.data(), w48.size(), "a", err);
  auto b = twill::decode_sample(w44.data(), w44.size(), "b", err);
  CHECK(a && a->frames == 48000 && a->source_channels == 2);
  CHECK(b && b->source_rate == 44100 && b->source_channels == 1);
  CHECK_MSG(b && std::abs(b->frames - 48000) <= 1, "resampled to %d frames", b ? b->frames : 0);
  // Resampled audio keeps its pitch: compare a few samples with the ideal 440 Hz sine at 48 kHz.
  double err_sum = 0;
  for (int i = 1000; b && i < 1100; ++i) err_sum += std::fabs(b->left(i) - 0.5 * std::sin(6.2831853 * 440 * i / 48000));
  CHECK_MSG(err_sum / 100 < 0.01, "mean error %.4f", err_sum / 100);
  // Kept at 16 bits and the file's own channels: the mono one is one channel, read on both sides.
  CHECK(a && a->channels == 2 && a->bytes() == size_t(a->frames) * 4);
  CHECK(b && b->channels == 1 && b->bytes() == size_t(b->frames) * 2 && b->left(1234) == b->right(1234));
  std::vector<uint8_t> junk(100, 7);
  CHECK(!twill::decode_sample(junk.data(), junk.size(), "junk", err));
  // FLAC: a quarter second of a 440 Hz sine at half scale, 44.1 kHz mono (made with sox).
  std::vector<uint8_t> flac;
  if (FILE* f = std::fopen((g_golden_dir + "/sine-440-44k1-mono.flac").c_str(), "rb")) {
    uint8_t buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) flac.insert(flac.end(), buf, buf + n);
    std::fclose(f);
  }
  auto c = twill::decode_sample(flac.data(), flac.size(), "c", err);
  CHECK_MSG(c && c->source_rate == 44100 && c->channels == 1 && std::abs(c->frames - 12000) <= 1, "%s", err.c_str());
  double peak = 0, cerr = 0;
  for (int i = 0; c && i < c->frames; ++i) peak = std::max(peak, double(std::fabs(c->left(i))));
  // Its phase is the generator's, so compare the zero crossings' spacing: 440 Hz at 48 kHz.
  int first = -1, last = -1, crossings = 0;
  for (int i = 1; c && i < c->frames; ++i)
    if (c->left(i - 1) < 0 && c->left(i) >= 0) {
      if (first < 0) first = i;
      last = i;
      ++crossings;
    }
  if (crossings > 1) cerr = std::fabs((crossings - 1) * 48000.0 / (last - first) - 440);
  CHECK_MSG(peak > 0.45 && peak < 0.55 && crossings > 1 && cerr < 1, "peak %.3f, %.2f Hz off", peak, cerr);
}

// A sampler track whose sample is `sample`, and the resolver the snapshot needs.
struct SamplerFixture {
  std::shared_ptr<const twill::SampleData> sample;
  twill::Project p = make_project();
  explicit SamplerFixture(std::shared_ptr<const twill::SampleData> s) : sample(std::move(s)) {
    p.tracks[0].instrument = twill::InstrumentType::Sampler;
    p.tracks[0].sampler.sample = "test.wav";
    p.tracks[0].voices = 4;
  }
  std::vector<float> render(float seconds) {
    twill::Engine e(16);
    e.submit(twill::build_snapshot(p, 16, 1, [&](const std::string&) { return sample.get(); }));
    e.play();
    std::vector<float> out(size_t(seconds * kRate) * 2);
    for (size_t pos = 0; pos < out.size() / 2; pos += 256)
      e.render(&out[pos * 2], int(std::min<size_t>(256, out.size() / 2 - pos)));
    return out;
  }
};

// A note cut off for a new one fades out instead of stopping dead: on a one-voice track, at a
// track's polyphony, and with every voice in the engine in use. A steady sine is cut at points
// across its cycle; around the cut, no step between samples may be much bigger than the sine's own.
void test_cut_notes_fade() {
  std::string err;
  std::vector<uint8_t> w = sine_wav(48000, 2, 3.0f);
  struct Case {
    int voices, pool;
  };
  for (const Case& k : {Case{1, 16}, Case{2, 16}, Case{8, 2}}) {
    for (int offset : {0, 7, 13, 19, 25}) {
      SamplerFixture f(twill::decode_sample(w.data(), w.size(), "s", err));
      f.p.tracks[0].voices = k.voices;
      const Tick at = Q + offset * 4;  // where in the old note's cycle the cut lands
      f.p.clips[0].notes = {note_at(0, 60, 2 * Q), note_at(Q / 2, 64, 2 * Q), note_at(at, 67, Q)};
      twill::Engine e(k.pool);
      e.submit(twill::build_snapshot(f.p, 16, 1, [&](const std::string&) { return f.sample.get(); }));
      e.play();
      std::vector<float> o(size_t(1.2 * 48000) * 2);
      for (size_t pos = 0; pos < o.size() / 2; pos += 256) e.render(&o[pos * 2], int(std::min<size_t>(256, o.size() / 2 - pos)));
      // The steady steps: the notes before the cut, and those after it.
      double steady = 0, worst = 0;
      const size_t c = size_t(double(at) / Q * 60.0 / f.p.tempo * 48000);
      for (size_t i = 2 * (c - 8000); i < 2 * (c - 1000); i += 2) steady = std::max(steady, double(std::fabs(o[i] - o[i - 2])));
      for (size_t i = 2 * (c + 1000); i < 2 * (c + 8000); i += 2) steady = std::max(steady, double(std::fabs(o[i] - o[i - 2])));
      for (size_t i = 2 * (c - 200); i < 2 * (c + 400); i += 2) worst = std::max(worst, double(std::fabs(o[i] - o[i - 2])));
      CHECK_MSG(worst < 1.3 * steady, "voices %d, pool %d, offset %d: step %.4f at the cut, %.4f steady", k.voices,
                k.pool, offset, worst, steady);
    }
  }
}

// --- Multisamples ----------------------------------------------------------------------------

// A DecentSampler preset: the zones, and what the documentation says about each attribute.
void test_dspreset_reader() {
  const std::string xml = R"(<?xml version="1.0" encoding="UTF-8"?>
<DecentSampler minVersion="1.0.0">
  <ui><tab><labeled-knob parameterName="Tone"/></tab></ui>
  <effects><effect type="reverb"/></effects>
  <groups globalVolume="-6dB" globalTuning="0.5" pan="20" attack="0.01" release="0.4" loopEnabled="true">
    <group name="Soft" groupVolume="0.5" groupPan="-10">
      <sample path="Samples/Soft C4.wav" rootNote="60" loNote="0" hiNote="65" loVel="0" hiVel="63" volume="0.5"
              tuning="-0.25" loopStart="100" loopEnd="999" loopCrossfade="50"/>
      <sample path="Samples\Soft G4.flac" rootNote="67" loNote="66" hiNote="127" hiVel="63" pan="-100"/>
      <sample path="Samples/Soft release.wav" rootNote="60" trigger="release"/>
    </group>
    <group name="Hits" seqMode="round_robin" transpose="12" loopEnabled="false">
      <sample path="hit1.wav" rootNote="48" loNote="48" hiNote="48" seqPosition="1"/>
      <sample path="hit2.wav" rootNote="48" loNote="48" hiNote="48" seqPosition="2"/>
    </group>
    <group enabled="false"><sample path="off.wav" rootNote="60"/></group>
  </groups>
</DecentSampler>)";
  twill::Multisample m;
  std::string err;
  CHECK_MSG(twill::read_dspreset(xml, "Libraries/Piano/", m, err), "%s", err.c_str());
  CHECK_MSG(m.zones.size() == 4, "%zu zones", m.zones.size());
  if (m.zones.size() == 4) {
    const twill::Zone& a = m.zones[0];
    CHECK(a.sample == "Libraries/Piano/Samples/Soft C4.wav" && a.root == 60 && a.lo_key == 0 && a.hi_key == 65);
    CHECK(a.lo_vel == 0 && a.hi_vel == 63);
    // The volumes multiply: -6 dB, then 0.5 and 0.5.
    CHECK_MSG(std::fabs(a.gain - std::pow(10.0f, -6 / 20.0f) * 0.25f) < 1e-4f, "gain %.4f", a.gain);
    CHECK(std::fabs(a.tune - 0.25f) < 1e-5f);              // 0.5 + -0.25
    CHECK(std::fabs(a.pan - 0.1f) < 1e-5f);                // 20 inherited, -10 for the group
    CHECK(a.loop && a.loop_start == 100 && a.loop_end == 999);
    CHECK(a.loop_crossfade == 50 && !a.crossfade_linear);  // equal power unless said
    CHECK(m.zones[1].sample == "Libraries/Piano/Samples/Soft G4.flac");  // backslashes are folders
    CHECK(std::fabs(m.zones[1].pan - -1.0f) < 1e-5f);     // -100 - 10, clamped
    // Transposed up 12: the zone answers the key 12 below, at its own pitch.
    const twill::Zone& h = m.zones[2];
    CHECK(h.lo_key == 36 && h.hi_key == 36 && h.root == 36 && !h.loop);
    CHECK(h.seq == twill::SeqMode::RoundRobin && h.seq_length == 2 && h.seq_position == 1 && m.zones[3].seq_position == 2);
    CHECK(h.seq_group != a.seq_group);
  }
  CHECK(m.has_envelope && std::fabs(m.envelope.attack - 0.01f) < 1e-6f && std::fabs(m.envelope.release - 0.4f) < 1e-6f);
  std::string unused;
  for (const std::string& u : m.unused) unused += u + ", ";
  CHECK(unused.find("crossfade") == std::string::npos);  // played now
  for (const char* want : {"effects", "the controls", "release triggers"})
    CHECK_MSG(unused.find(want) != std::string::npos, "unused: %s (no %s)", unused.c_str(), want);
  CHECK(m.lowest_key() == 0 && m.highest_key() == 127);
  CHECK(!twill::read_dspreset("<html/>", "", m, err) && !err.empty());
  CHECK(!twill::read_dspreset("<DecentSampler><groups/></DecentSampler>", "", m, err));
}

// Playing a multisample: zones by key and velocity, layers, and each round-robin mode.
void test_multisample_playing() {
  // Each zone's sample is a constant level of its own, so the level heard says which played.
  std::map<std::string, std::shared_ptr<twill::SampleData>> samples;
  auto level_sample = [&](const std::string& name, float level) {
    auto d = std::make_shared<twill::SampleData>();
    d->source_rate = 48000;
    d->set_from_float(std::vector<float>(48000, level), 1);
    samples[name] = d;
  };
  twill::Multisample m;
  auto zone = [&](const char* name, float level, int lo, int hi, int lo_vel = 0, int hi_vel = 127) {
    level_sample(name, level);
    twill::Zone z;
    z.sample = name;
    z.lo_key = lo, z.hi_key = hi, z.lo_vel = lo_vel, z.hi_vel = hi_vel, z.root = lo;
    m.zones.push_back(z);
    return &m.zones.back();
  };
  zone("low", 0.1f, 0, 59);
  zone("soft", 0.2f, 60, 69, 0, 63);
  zone("loud", 0.3f, 60, 69, 64, 127);
  zone("layer1", 0.1f, 70, 70);
  zone("layer2", 0.1f, 70, 70);
  for (int i = 0; i < 3; ++i) {  // a round robin of three on key 80
    twill::Zone* z = zone(i == 0 ? "rr1" : i == 1 ? "rr2" : "rr3", 0.1f * (i + 1), 80, 80);
    z->seq = twill::SeqMode::RoundRobin, z->seq_group = 5, z->seq_length = 3, z->seq_position = i + 1;
  }
  for (int i = 0; i < 3; ++i) {  // random, never twice running, on key 90
    twill::Zone* z = zone(i == 0 ? "rand1" : i == 1 ? "rand2" : "rand3", 0.1f * (i + 1), 90, 90);
    z->seq = twill::SeqMode::Random, z->seq_group = 6;
  }
  twill::Project p = make_project();
  p.tracks[0].instrument = twill::InstrumentType::Sampler;
  p.tracks[0].sampler.mode = twill::SamplerMode::Multi;
  p.tracks[0].sampler.preset = "test.dspreset";
  p.tracks[0].voices = 8;
  p.tracks[0].tone.attack = 0;
  p.tracks[0].tone.sustain = 1;
  p.tracks[0].level = 0.5f;
  twill::Engine e(16);
  e.submit(twill::build_snapshot(p, 16, 1, [&](const std::string& path) { return samples.count(path) ? samples[path].get() : nullptr; },
                                 [&](const std::string&) { return &m; }));
  // One live note at a time: its level a moment in, and how many voices it took.
  std::vector<float> buf(2 * 4800);
  auto play = [&](int pitch, int velocity, int* voices = nullptr) {
    e.live_note(0, uint8_t(pitch), uint8_t(velocity));
    e.render(buf.data(), 4800);
    const float level = std::fabs(buf[2 * 4000]);
    if (voices) *voices = e.active_voices();
    e.live_note(0, uint8_t(pitch), 0);
    e.render(buf.data(), 4800);
    e.render(buf.data(), 4800);  // let it die away
    return level;
  };
  const float low = play(40, 127), soft = play(65, 40), loud = play(65, 127);
  CHECK_MSG(low > 0 && soft > 0 && loud > soft, "low %.3f, soft %.3f, loud %.3f", low, soft, loud);
  CHECK(play(65, 64) > 0 && play(127, 127) == 0);  // velocity 64 is the loud zone's; nothing up at 127
  int voices = 0;
  play(70, 127, &voices);
  CHECK_MSG(voices == 2, "%d voices for two layers", voices);
  // Round robin: 1, 2, 3, then 1 again.
  float rr[4];
  for (float& v : rr) v = play(80, 127);
  CHECK_MSG(rr[0] < rr[1] && rr[1] < rr[2] && std::fabs(rr[3] - rr[0]) < 1e-4f, "%.3f %.3f %.3f %.3f", rr[0], rr[1], rr[2], rr[3]);
  // Random: one zone each time, never the same twice running, and all three come up.
  float last = -1;
  bool repeat = false;
  std::set<int> heard;
  for (int i = 0; i < 30; ++i) {
    int vcount = 0;
    const float v = play(90, 127, &vcount);
    CHECK(vcount == 1);
    repeat |= std::fabs(v - last) < 1e-4f;
    heard.insert(int(std::lround(v * 1000)));
    last = v;
  }
  CHECK_MSG(!repeat && heard.size() == 3, "repeat %d, %zu different", repeat, heard.size());
  // A held note keeps playing through an edit (any new snapshot, such as a track renamed).
  // (Key 2, near the zone's root, so its second of sample lasts.)
  e.live_note(0, 2, 127);
  e.render(buf.data(), 4800);
  p.tracks.emplace_back();  // another track, renamed
  p.tracks.back().name = "Renamed";
  e.submit(twill::build_snapshot(p, 16, 2, [&](const std::string& path) { return samples.count(path) ? samples[path].get() : nullptr; },
                                 [&](const std::string&) { return &m; }));
  e.render(buf.data(), 4800);
  CHECK_MSG(e.active_voices() == 1 && std::fabs(buf[2 * 4000]) > 0, "%d voices after an edit", e.active_voices());
  // The zone map can see which zone it is ("low", the first).
  std::vector<int> sounding;
  e.sounding_zones(0, sounding);
  CHECK_MSG(sounding.size() == 1 && sounding[0] == 0, "%zu sounding", sounding.size());
  e.sounding_zones(1, sounding);
  CHECK(sounding.empty());
  e.live_note(0, 2, 0);
}

// A looped zone keeps playing past its sample's end while the note is held; an unlooped one stops.
// The send effects sleep once they have nothing left to play, and wake with the next thing sent:
// a burst into each plays its tail (the delay's echoes over a second later), then exact silence,
// then a second burst sounds again.
void test_dry_span_wake() {
  twill::Effects reference, candidate;
  twill::MixSettings mix;
  constexpr int frames = twill::Engine::kSubBlock;
  float bus[2 * frames] = {};
  bool skipped = false;
  float peak = 0;
  for (int span = 0; span < 650; ++span) {
    const bool burst = span == 521 || span == 554;
    const int grids = 73 + span % 9;
    const float tempo = span < 540 ? 119.0f : 153.0f;
    mix.chorus_rate = float(span % 47) / 47;
    const bool dry = !burst && candidate.advance_dry(mix, tempo, 4, frames, grids);
    skipped |= dry;
    for (int j = 0; j < grids; ++j) {
      float expected[2 * frames] = {}, actual[2 * frames] = {};
      bus[0] = burst && j == 0 ? 0.75f : 0;
      reference.process(mix, tempo, bus, bus, bus, expected, frames);
      if (!dry) candidate.process(mix, tempo, bus, bus, bus, actual, frames);
      CHECK(std::memcmp(expected, actual, sizeof expected) == 0);
      for (float sample : expected) peak = std::max(peak, std::fabs(sample));
    }
  }
  CHECK(skipped);
  CHECK(peak > 0);
}

void test_effects_sleep_and_wake() {
  for (int which = 0; which < 3; ++which) {
    twill::Effects fx;
    twill::MixSettings m;
    const int n = 64;
    std::vector<float> in(2 * n), none(2 * n, 0.0f), out(2 * n);
    auto block = [&](bool burst) {
      for (int i = 0; i < 2 * n; ++i) in[size_t(i)] = burst ? 0.5f * std::sin(0.3f * float(i)) : 0;
      std::fill(out.begin(), out.end(), 0.0f);
      fx.process(m, 120, which == 0 ? in.data() : none.data(), which == 1 ? in.data() : none.data(),
                 which == 2 ? in.data() : none.data(), out.data(), n);
      float peak = 0;
      for (float x : out) peak = std::max(peak, std::fabs(x));
      return peak;
    };
    for (int b = 0; b < 40; ++b) block(true);
    float tail = 0;  // 1 to 1.5 s after the burst
    // The clean reverb's tail takes about 8 s to fall below -120 dB, then sleeps a second later.
    for (int b = 0; b < 12000; ++b) {
      const float p = block(false);
      if (b >= 750 && b < 1125) tail = std::max(tail, p);
    }
    const float asleep = block(false);
    float woke = 0;
    for (int b = 0; b < 640; ++b) woke = std::max(woke, block(b < 40));  // the delay's first echo: 375 ms
    CHECK_MSG(which == 0 || tail > 1e-3f, "effect %d: tail %g", which, tail);  // the chorus has none
    CHECK_MSG(asleep == 0, "effect %d: %g while asleep", which, asleep);
    CHECK_MSG(woke > 0.01f, "effect %d: %g after waking", which, woke);
  }
}

// The drive's tanh, approximated: within 0.0001 everywhere, and exactly +-1 far out.
// The reverb, clean and Lo-fi: the same at first; the Lo-fi tail stops at about 3.3 s (default size),
// the clean one fades on. Switching starts the other one empty.
void test_reverb_types() {
  float early[2] = {}, late[2] = {};
  for (int lofi = 0; lofi < 2; ++lofi) {
    twill::Effects fx;
    twill::MixSettings m;
    m.reverb_lofi = lofi == 1;
    const int n = 256;
    std::vector<float> in(2 * n), none(2 * n, 0.0f), out(2 * n);
    for (int b = 0; b < 48000 * 5 / n; ++b) {
      for (int i = 0; i < n; ++i) in[size_t(2 * i)] = in[size_t(2 * i + 1)] = b * n + i < 4800 ? 0.5f * std::sin(0.0576f * float(b * n + i)) : 0;
      std::fill(out.begin(), out.end(), 0.0f);
      fx.process(m, 120, none.data(), none.data(), in.data(), out.data(), n);
      const double t = double(b * n) / 48000;
      for (float x : out) {
        if (t >= 0.25 && t < 0.75) early[lofi] = std::max(early[lofi], std::fabs(x));
        if (t >= 4.0) late[lofi] = std::max(late[lofi], std::fabs(x));
      }
    }
  }
  CHECK_MSG(std::fabs(early[0] - early[1]) < 0.1f * early[0], "early peaks %g, %g", early[0], early[1]);
  CHECK_MSG(late[1] == 0, "Lo-fi still playing at 4 s: %g", late[1]);
  CHECK_MSG(late[0] > 1e-5f, "clean tail gone at 4 s: %g", late[0]);
}

void test_fast_tanh() {
  float worst = 0;
  for (int i = -20000; i <= 20000; ++i) {
    const float x = i / 1000.0f;
    worst = std::max(worst, std::fabs(twill::fast_tanh(x) - std::tanh(x)));
  }
  CHECK_MSG(worst < 1e-4f, "off by %g", worst);
  CHECK(twill::fast_tanh(50) == 1 && twill::fast_tanh(-50) == -1 && twill::fast_tanh(0) == 0);
}

// A note on a preset with two layers plays both, and counts once against the track's voices: two
// voices hold two notes, four layers sounding (they used to count twice, cutting the first note off).
void test_multisample_layers_count_once() {
  auto d = std::make_shared<twill::SampleData>();
  d->source_rate = 48000;
  d->set_from_float(std::vector<float>(48000, 0.3f), 1);
  twill::Multisample m;
  for (int layer = 0; layer < 2; ++layer) {
    twill::Zone z;
    z.sample = "layer.wav";
    z.root = 60;
    m.zones.push_back(z);
  }
  twill::Project p = make_project();
  p.tracks[0].instrument = twill::InstrumentType::Sampler;
  p.tracks[0].sampler.mode = twill::SamplerMode::Multi;
  p.tracks[0].sampler.preset = "x.dspreset";
  p.tracks[0].voices = 2;
  p.tracks[0].tone.attack = 0;
  p.tracks[0].tone.sustain = 1;
  twill::Engine e(8);
  e.submit(twill::build_snapshot(p, 16, 1, [&](const std::string&) { return d.get(); },
                                 [&](const std::string&) { return &m; }));
  std::vector<float> buf(2 * 4800);
  e.live_note(0, 60, 127);
  e.render(buf.data(), 2400);
  e.live_note(0, 64, 127);
  e.render(buf.data(), 4800);
  std::vector<int> zones;
  e.sounding_zones(0, zones);
  CHECK_MSG(zones.size() == 4, "%zu layers sounding", zones.size());
}

void test_multisample_loop() {
  auto d = std::make_shared<twill::SampleData>();
  d->source_rate = 48000;
  d->set_from_float(std::vector<float>(4800, 0.3f), 1);  // a tenth of a second
  for (bool looped : {false, true}) {
    twill::Multisample m;
    twill::Zone z;
    z.sample = "short.wav";
    z.root = 60;
    z.loop = looped;
    z.loop_start = 1000;
    z.loop_end = 3999;
    m.zones.push_back(z);
    twill::Project p = make_project();
    p.tracks[0].instrument = twill::InstrumentType::Sampler;
    p.tracks[0].sampler.mode = twill::SamplerMode::Multi;
    p.tracks[0].sampler.preset = "x.dspreset";
    p.tracks[0].tone.attack = 0;
    p.tracks[0].tone.sustain = 1;
    twill::Engine e(8);
    e.submit(twill::build_snapshot(p, 16, 1, [&](const std::string&) { return d.get(); },
                                   [&](const std::string&) { return &m; }));
    std::vector<float> buf(2 * 24000);
    e.live_note(0, 60, 127);
    e.render(buf.data(), 24000);  // half a second: five times the sample's length
    const float late = std::fabs(buf[2 * 20000]);
    CHECK_MSG(looped ? late > 0.05f : late == 0, "%s: %.3f at 0.42 s", looped ? "looped" : "not looped", late);
    e.live_note(0, 60, 0);
  }
}

// Zero crossings per second on the left channel: twice the frequency.
double frequency(const std::vector<float>& st, int from, int to) {
  int crossings = 0;
  for (int i = from + 1; i < to; ++i) crossings += (st[size_t(2 * i - 2)] < 0) != (st[size_t(2 * i)] < 0);
  return crossings / 2.0 / (double(to - from) / kRate);
}

void test_sampler_pitch_follows_note() {
  std::string err;
  std::vector<uint8_t> w = sine_wav(48000, 2);
  SamplerFixture f(twill::decode_sample(w.data(), w.size(), "s", err));
  f.p.clips[0].notes = {note_at(0, 60, 2 * Q), note_at(4 * Q, 72, 2 * Q)};  // root, then an octave up
  std::vector<float> out = f.render(3.0f);
  const double f1 = frequency(out, 2000, 20000), f2 = frequency(out, 98000, 116000);
  CHECK_MSG(std::fabs(f1 - 440) < 8, "root note plays at %.1f Hz", f1);
  CHECK_MSG(std::fabs(f2 - 880) < 12, "an octave up plays at %.1f Hz", f2);
}

void test_sampler_slices_and_kit() {
  // A sample of eight equal "slices", each a constant level 1/8, 2/8, ...
  auto s = std::make_shared<twill::SampleData>();
  std::vector<float> d(16000);
  for (int i = 0; i < 8000; ++i) d[size_t(2 * i)] = d[size_t(2 * i + 1)] = (i / 1000 + 1) / 8.0f;
  s->set_from_float(d, 2);
  SamplerFixture f(s);
  f.p.tracks[0].sampler.mode = twill::SamplerMode::Slice;
  f.p.tracks[0].sampler.slices = 8;
  f.p.tracks[0].sampler.root = 60;
  f.p.tracks[0].level = 1;
  f.p.tracks[0].tone.attack = 0;
  f.p.clips[0].notes = {note_at(0, 63, Q / 4)};  // slice 4: level 4/8
  std::vector<float> out = f.render(0.1f);
  // Mid-slice, past the attack: the envelope is up and the level is slice 4's.
  const float v = out[2 * 600];
  CHECK_MSG(std::fabs(v - std::tanh(0.5f * 100 / 127.0f)) < 0.05f, "slice 4 level %.3f", v);
  f.p.clips[0].notes = {note_at(0, 59, Q / 4)};  // below the root: no slice, silence
  out = f.render(0.1f);
  CHECK(*std::max_element(out.begin(), out.end()) == 0);

  // Kit: note 36 + i plays slot i; an empty slot is silent.
  f.p.tracks[0].sampler.mode = twill::SamplerMode::Kit;
  f.p.tracks[0].sampler.kit[2].sample = "test.wav";
  f.p.clips[0].notes = {note_at(0, twill::kKitFirstNote + 2, Q / 4)};
  out = f.render(0.05f);
  CHECK(*std::max_element(out.begin(), out.end()) > 0.05f);
  f.p.clips[0].notes = {note_at(0, twill::kKitFirstNote + 3, Q / 4)};
  out = f.render(0.05f);
  CHECK(*std::max_element(out.begin(), out.end()) == 0);
}

// In a kit, Voices counts per drum: two drums at once both play even at one voice, while a drum
// hit again still cuts off its own last hit.
// Slicing at transients: a "drum loop" of four decaying noise hits at uneven places and levels.
void test_sampler_transient_slices() {
  auto s = std::make_shared<twill::SampleData>();
  std::vector<float> buf(96000, 0.0f);
  const int hits[4] = {0, 9000, 21000, 33500};
  const float levels[4] = {0.9f, 0.6f, 0.15f, 0.8f};
  uint32_t rng = 1;
  for (int h = 0; h < 4; ++h)
    for (int i = 0; i < 6000; ++i) {
      rng = rng * 1664525u + 1013904223u;
      const float noise = (rng >> 8) / float(1 << 24) * 2 - 1;
      const float x = levels[h] * noise * std::exp(-i / 1200.0f);
      buf[size_t(2 * (hits[h] + i))] = buf[size_t(2 * (hits[h] + i) + 1)] = x;
    }
  s->set_from_float(buf, 2);
  s->onsets = twill::find_onsets(*s);
  // The hit at the very start is the sample's start, not an onset.
  CHECK_MSG(s->onsets.size() == 3, "%zu onsets", s->onsets.size());
  for (size_t i = 0; i < s->onsets.size() && i < 3; ++i)
    CHECK_MSG(s->onsets[i].frame <= hits[i + 1] && s->onsets[i].frame > hits[i + 1] - 100, "onset %zu at %d", i,
              s->onsets[i].frame);

  std::vector<int> all = twill::transient_slices(*s, 0, 1, 16);
  CHECK(all.size() == 5 && all.front() == 0 && all.back() == 48000);
  // Room for three slices: the quietest hit isn't a slice of its own.
  std::vector<int> three = twill::transient_slices(*s, 0, 1, 3);
  CHECK(three.size() == 4);
  if (three.size() == 4) CHECK(std::abs(three[1] - 9000) < 100 && std::abs(three[2] - 33500) < 100);

  // The engine plays slice 2 (root + 2) from the third hit.
  SamplerFixture f(s);
  f.p.tracks[0].sampler.mode = twill::SamplerMode::Slice;
  f.p.tracks[0].sampler.slice_transients = true;
  f.p.tracks[0].sampler.root = 60;
  f.p.tracks[0].tone.attack = 0;
  f.p.clips[0].notes = {note_at(0, 62, Q)};
  std::vector<float> out = f.render(0.2f);
  const int d = twill::Engine::kOutputDelay;
  float first = 0;
  for (int i = d; i < d + 200; ++i) first = std::max(first, std::fabs(out[size_t(2 * i)]));
  CHECK_MSG(first > 0.05f && first < 0.2f, "slice 2 starts at level %.3f", first);  // the 0.15 hit, not the 0.9
  // And slice 3 ends where the sample does: no slice 4.
  f.p.clips[0].notes = {note_at(0, 64, Q)};
  out = f.render(0.1f);
  float any = 0;
  for (float x : out) any = std::max(any, std::fabs(x));
  CHECK(any == 0);
}

void test_kit_voices_per_drum() {
  auto s = std::make_shared<twill::SampleData>();
  s->set_from_float(std::vector<float>(96000, 0.1f), 2);  // one second of a constant level, so overlapping hits add up
  SamplerFixture f(s);
  f.p.tracks[0].sampler.mode = twill::SamplerMode::Kit;
  f.p.tracks[0].sampler.kit[0].sample = "test.wav";
  f.p.tracks[0].sampler.kit[2].sample = "test.wav";
  f.p.tracks[0].voices = 1;
  f.p.tracks[0].level = 1;
  f.p.tracks[0].tone.attack = 0;
  f.p.tracks[0].tone.sustain = 1;
  auto level_at = [&](int frame) {
    std::vector<float> out = f.render(0.4f);
    return out[2 * size_t(frame)];
  };
  f.p.clips[0].notes = {note_at(0, twill::kKitFirstNote, Q)};
  const float one = level_at(2400);
  f.p.clips[0].notes = {note_at(0, twill::kKitFirstNote, Q), note_at(0, twill::kKitFirstNote + 2, Q)};
  const float two = level_at(2400);
  CHECK_MSG(two > 1.8f * one, "kick %.3f, kick + snare %.3f", one, two);
  f.p.clips[0].notes = {note_at(0, twill::kKitFirstNote, Q), note_at(Q / 4, twill::kKitFirstNote, Q)};
  const float again = level_at(9600);  // after the second hit: it replaced the first
  CHECK_MSG(again < 1.2f * one, "kick then kick %.3f", again);
}

void test_kit_one_shot() {
  // Kit drums play to the end of the sample: a very short note with the shortest release still
  // sounds after the note has ended. Voices per drum still decide whether hits of the same drum
  // overlap, and Single mode still stops at the note's end.
  auto s = std::make_shared<twill::SampleData>();
  s->set_from_float(std::vector<float>(96000, 0.1f), 2);  // one second at a constant level
  SamplerFixture f(s);
  twill::Track& t = f.p.tracks[0];
  t.sampler.mode = twill::SamplerMode::Kit;
  t.sampler.kit[0].sample = "test.wav";
  t.voices = 4;
  t.level = 1;
  t.tone.attack = 0;
  t.tone.sustain = 1;
  t.tone.release = 0;
  auto at = [](const std::vector<float>& o, double seconds) { return std::fabs(o[2 * size_t(seconds * 48000)]); };
  f.p.clips[0].notes = {note_at(0, twill::kKitFirstNote, Q / 16)};
  std::vector<float> out = f.render(1.2f);
  const float early = at(out, 0.02), late = at(out, 0.8), after = at(out, 1.1);
  CHECK_MSG(late > 0.9f * early, "kit drum at 0.02 s %.3f, at 0.8 s %.3f", early, late);
  CHECK_MSG(after == 0, "after the sample ends %.3f", after);
  // At one voice per drum, a second hit still replaces the first.
  t.voices = 1;
  f.p.clips[0].notes = {note_at(0, twill::kKitFirstNote, Q / 16), note_at(Q / 2, twill::kKitFirstNote, Q / 16)};
  out = f.render(1.2f);
  const float again = at(out, 0.5);  // well after the second hit (0.25 s at the fixture's tempo)
  CHECK_MSG(again < 1.2f * early, "hit twice %.3f, once %.3f", again, early);
  // At more, they overlap.
  t.voices = 4;
  out = f.render(1.2f);
  CHECK_MSG(at(out, 0.5) > 1.8f * early, "hit twice at 4 voices %.3f, once %.3f", at(out, 0.5), early);
  // A slot's decay fades the hit out: at 0.5 (about 300 ms to -60 dB) it's quieter at 0.1 s, gone by
  // 0.5 s, and the full sample still plays when it's back at 1.
  t.sampler.kit[0].decay = 0.5f;
  CHECK(twill::kit_decay_seconds(0.5f) > 0.25f && twill::kit_decay_seconds(0.5f) < 0.4f);
  CHECK(twill::kit_decay_seconds(1) == 0);
  f.p.clips[0].notes = {note_at(0, twill::kKitFirstNote, Q / 16)};
  out = f.render(1.2f);
  CHECK_MSG(at(out, 0.1) < 0.5f * early && at(out, 0.1) > 0.05f * early, "decay 0.5 at 0.1 s %.4f", at(out, 0.1));
  CHECK_MSG(at(out, 0.5) == 0, "decay 0.5 at 0.5 s %.4f", at(out, 0.5));
  t.sampler.kit[0].decay = 1;
  t.sampler.mode = twill::SamplerMode::Single;
  t.sampler.sample = "test.wav";
  f.p.clips[0].notes = {note_at(0, 60, Q / 16)};
  out = f.render(1.2f);
  CHECK_MSG(at(out, 0.8) < 0.01f * early, "single mode after the note %.3f", at(out, 0.8));
}

void test_sampler_loop_sustains() {
  // A 0.1 s sample, looped, under a 1 s note keeps sounding; unlooped it stops.
  std::string err;
  std::vector<uint8_t> w = sine_wav(48000, 2, 0.1f);
  SamplerFixture f(twill::decode_sample(w.data(), w.size(), "s", err));
  f.p.clips[0].notes = {note_at(0, 60, 2 * Q)};
  auto tail_peak = [](const std::vector<float>& o) {
    float pk = 0;
    for (size_t i = 2 * 24000; i < 2 * 30000; ++i) pk = std::max(pk, std::fabs(o[i]));
    return pk;
  };
  CHECK(tail_peak(f.render(1.0f)) == 0);
  f.p.tracks[0].sampler.loop = twill::LoopMode::Forward;
  CHECK(tail_peak(f.render(1.0f)) > 0.1f);
  f.p.tracks[0].sampler.loop = twill::LoopMode::PingPong;
  CHECK(tail_peak(f.render(1.0f)) > 0.1f);
}

void test_filter_darkens() {
  // White-ish noise through the low-pass at a low cutoff loses most of its high frequencies.
  auto s = std::make_shared<twill::SampleData>();
  std::vector<float> d(96000);
  uint32_t x = 1;
  for (float& v : d) {
    x = x * 1664525u + 1013904223u;
    v = (int32_t(x) >> 8) / float(1 << 23) * 0.5f;
  }
  s->set_from_float(d, 2);
  SamplerFixture f(s);
  f.p.clips[0].notes = {note_at(0, 60, 2 * Q)};
  auto hf = [](const std::vector<float>& o) {  // energy of the first difference: high frequencies
    double e = 0;
    for (size_t i = 2 * 2000 + 2; i < 2 * 20000; i += 2) e += double(o[i] - o[i - 2]) * (o[i] - o[i - 2]);
    return e;
  };
  const double open = hf(f.render(0.5f));
  f.p.tracks[0].tone.filter = twill::FilterType::LowPass;
  f.p.tracks[0].tone.cutoff = 0.3f;  // about 160 Hz
  const double closed = hf(f.render(0.5f));
  CHECK_MSG(closed < open * 0.05, "high-frequency energy %.3g open, %.3g filtered", open, closed);
}

void test_modulators() {
  // An LFO on pitch makes a steady sine waver; an envelope on cutoff makes noise bright, then dark.
  std::string err;
  std::vector<uint8_t> w = sine_wav(48000, 2, 2.0f);
  SamplerFixture f(twill::decode_sample(w.data(), w.size(), "s", err));
  f.p.clips[0].notes = {note_at(0, 60, 4 * Q)};
  const std::vector<float> plain = f.render(1.5f);
  twill::Modulator& lfo = f.p.tracks[0].mods[0];
  lfo.type = twill::ModType::Lfo;
  lfo.dest = twill::kParamPitch;
  lfo.depth = 0.5f;  // +-12 semitones
  lfo.rate = 0.25f;  // about 0.22 Hz: one slow sweep across the test
  const std::vector<float> wobbly = f.render(1.5f);
  const double a = frequency(wobbly, 2000, 14000), b = frequency(wobbly, 48000, 60000);
  CHECK_MSG(std::fabs(a - b) > 40, "pitch LFO: %.0f Hz then %.0f Hz", a, b);
  CHECK(std::fabs(frequency(plain, 2000, 14000) - frequency(plain, 48000, 60000)) < 8);

  auto noise = std::make_shared<twill::SampleData>();
  std::vector<float> nd(192000);
  uint32_t x = 7;
  for (float& v : nd) {
    x = x * 1664525u + 1013904223u;
    v = (int32_t(x) >> 8) / float(1 << 23) * 0.5f;
  }
  noise->set_from_float(nd, 2);
  SamplerFixture g(noise);
  g.p.clips[0].notes = {note_at(0, 60, 4 * Q)};
  g.p.tracks[0].tone.filter = twill::FilterType::LowPass;
  g.p.tracks[0].tone.cutoff = 0.2f;
  twill::Modulator& env = g.p.tracks[0].mods[2];
  env.type = twill::ModType::Envelope;
  env.dest = twill::kParamCutoff;
  env.depth = 0.8f;
  env.decay = 0.45f;  // about 60 ms
  std::vector<float> out = g.render(1.0f);
  auto hf = [&](int from, int to) {
    double e = 0;
    for (int i = from + 1; i < to; ++i) e += std::pow(double(out[size_t(2 * i)] - out[size_t(2 * i - 2)]), 2);
    return e;
  };
  CHECK_MSG(hf(500, 2500) > 20 * hf(30000, 32000), "bright %.3g, later %.3g", hf(500, 2500), hf(30000, 32000));
}

void test_lfo_phase_modes() {
  // A square LFO on pitch (+-12 semitones): high for the first half of each cycle, low after.
  // Returns the pitch near the start of a note at `at`.
  auto pitch_at = [](Tick at, bool sync, bool retrigger, float rate) {
    std::string err;
    std::vector<uint8_t> w = sine_wav(48000, 2, 2.0f);
    SamplerFixture f(twill::decode_sample(w.data(), w.size(), "s", err));
    f.p.clips[0].notes = {note_at(0, 60, Q), note_at(at, 60, Q)};
    twill::Modulator& lfo = f.p.tracks[0].mods[0];
    lfo.type = twill::ModType::Lfo;
    lfo.dest = twill::kParamPitch;
    lfo.depth = 0.5f;
    lfo.shape = twill::LfoShape::Square;
    lfo.sync = sync;
    lfo.rate = rate;
    lfo.retrigger = retrigger;
    const std::vector<float> out = f.render(2.5f);
    const int s = int(int64_t(at) * kRate * 60 / (120 * Q));  // 120 BPM
    return frequency(out, s + 1000, s + 6000);
  };
  // Free, about 0.67 Hz (1.5 s a cycle): a note 1 s in starts high when it restarts the LFO, low
  // when the LFO runs on.
  const float free_rate = std::log(0.667f / 0.05f) / std::log(400.0f);
  const double each = pitch_at(2 * Q, false, true, free_rate), run = pitch_at(2 * Q, false, false, free_rate);
  CHECK_MSG(each > 1.5 * run, "free LFO: each note %.0f Hz, running %.0f Hz", each, run);
  // Synced to 1 bar: a note on beat 3 is in the low half when following the song.
  const float bar = 2 / 6.0f;
  const double each_s = pitch_at(2 * Q, true, true, bar), song = pitch_at(2 * Q, true, false, bar);
  CHECK_MSG(each_s > 1.5 * song, "synced LFO: each note %.0f Hz, following the song %.0f Hz", each_s, song);
  // ... and on the next downbeat it is high again, whatever came before.
  const double downbeat = pitch_at(4 * Q, true, false, bar);
  CHECK_MSG(downbeat > 1.5 * song, "synced LFO on the downbeat: %.0f Hz", downbeat);
}

void test_automation_lane() {
  // A level lane from 0 to 1 across the clip: quiet at first, loud at the end.
  std::string err;
  std::vector<uint8_t> w = sine_wav(48000, 2, 2.0f);
  SamplerFixture f(twill::decode_sample(w.data(), w.size(), "s", err));
  f.p.clips[0].notes = {note_at(0, 60, 4 * Q)};
  twill::Lane lane;
  lane.param = twill::kParamLevel;
  lane.set_point(0, 0);
  lane.set_point(4 * Q, 1);
  f.p.clips[0].lanes = {lane};
  std::vector<float> out = f.render(1.9f);
  auto peak = [&](int from, int to) {
    float pk = 0;
    for (int i = from; i < to; ++i) pk = std::max(pk, std::fabs(out[size_t(2 * i)]));
    return pk;
  };
  const float early = peak(1000, 5000), late = peak(80000, 88000);
  CHECK_MSG(early < 0.1f && late > 0.25f, "level lane: %.3f early, %.3f late", early, late);
  CHECK(lane.value_at(2 * Q) == 0.5f);
  CHECK(lane.value_at(-10) == 0 && lane.value_at(99 * Q) == 1);
}

void test_send_effects() {
  // A 10 ms burst. Sent to the delay at 1/4 (120 BPM: 24000 samples), it echoes there.
  auto click = std::make_shared<twill::SampleData>();
  click->set_from_float(std::vector<float>(960, 0.5f), 2);
  SamplerFixture f(click);
  f.p.tracks[0].tone.attack = 0;
  f.p.clips[0].notes = {note_at(0, 60, Q / 8)};
  auto energy = [](const std::vector<float>& o, int from, int to) {
    double e = 0;
    for (int i = from; i < to; ++i) e += double(o[size_t(2 * i)]) * o[size_t(2 * i)] + double(o[size_t(2 * i + 1)]) * o[size_t(2 * i + 1)];
    return e;
  };
  const std::vector<float> dry = f.render(1.0f);
  CHECK(energy(dry, 1000, 48000) == 0);  // nothing after the click without sends

  f.p.tracks[0].send_delay = 1;
  f.p.mix.delay_time = 5 / 8.0f;  // 1/4
  f.p.mix.delay_feedback = 0;
  const std::vector<float> echo = f.render(1.0f);
  CHECK_MSG(energy(echo, 24000, 24500) > 1, "echo energy %.4f", energy(echo, 24000, 24500));
  CHECK(energy(echo, 1000, 23800) < 1e-6);

  f.p.tracks[0].send_delay = 0;
  f.p.tracks[0].send_reverb = 1;
  const std::vector<float> wet = f.render(1.0f);
  CHECK_MSG(energy(wet, 4800, 24000) > 1e-4, "reverb tail energy %.6f", energy(wet, 4800, 24000));
}

// Helper threads rendering voices change nothing: the demo song with a second Chords and Pad, sends
// on, renders the same, sample for sample, with none, one and three, at two callback sizes.
void test_subdivision_dispatch() {
  using namespace twill::dispatch;
  const int voice_costs[8] = {576, 448, 384, 384, 192, 128, 64, 64};
  SubdivisionJob jobs[9];
  for (int i = 0; i < 8; ++i) jobs[i] = SubdivisionJob{WorkKind::Voice, voice_costs[i], 64, 0};
  jobs[8] = SubdivisionJob{WorkKind::Mix, 64 * 8 * kMixVoiceBlockTickCost, 64, 8};
  auto validate = [&](int job_count, int lanes, const SubdivisionJob* input,
                      const SubdivisionBatchResult& result) {
    std::vector<std::vector<int>> covered(static_cast<size_t>(job_count));
    std::vector<int64_t> costs(static_cast<size_t>(job_count), 0);
    for (int j = 0; j < job_count; ++j) {
      covered[size_t(j)].assign(size_t(input[j].blocks), 0);
      for (const SubjobLedgerEntry& e : result.ledger)
        if (e.job == j) {
          CHECK(e.end - e.start == e.cost);
          CHECK(e.start >= 0 && e.end <= result.ticks);
          CHECK(e.lane >= 0 && e.lane < lanes);
          costs[size_t(j)] += e.cost;
          for (int b = e.block_start; b < e.block_start + e.block_count; ++b) {
            CHECK(b >= 0 && b < input[j].blocks);
            CHECK(covered[size_t(j)][size_t(b)] == 0);
            covered[size_t(j)][size_t(b)] = 1;
          }
        }
      CHECK(costs[size_t(j)] == input[j].cost);
      for (int seen : covered[size_t(j)]) CHECK(seen == 1);
    }
    int64_t useful = 0;
    for (int j = 0; j < job_count; ++j) useful += input[j].cost;
    CHECK(result.useful == useful);
    CHECK(result.idle == int64_t(lanes) * result.ticks - result.useful);
    CHECK(result.sync == result.claim_attempts + result.completion_publications + result.barrier_arrivals +
                            result.wake_notifications);
  };
  const SubdivisionBatchResult merged = schedule_subdivision_batch(jobs, 9, 3, ScheduleKind::Merged);
  const SubdivisionBatchResult cand = schedule_subdivision_batch(jobs, 9, 3, ScheduleKind::Subdivision);
  validate(9, 3, jobs, merged);
  validate(9, 3, jobs, cand);
  CHECK(cand.ticks * 100 <= merged.ticks * 70);
  CHECK(cand.idle * 2 <= merged.idle);
  CHECK(cand.sync * 2 <= merged.sync);
  CHECK(cand.claim_attempts == 0 && cand.completion_publications == 0);
  CHECK(cand.barrier_arrivals == 6 && cand.wake_notifications == 1);
  const SubdivisionBatchResult serial = schedule_subdivision_batch(jobs, 9, 1, ScheduleKind::Subdivision);
  CHECK(serial.ticks == serial.useful);
  CHECK(serial.sync == 0);
  validate(9, 1, jobs, serial);
  const SubdivisionBatchResult two_lanes = schedule_subdivision_batch(jobs, 9, 2, ScheduleKind::Subdivision);
  CHECK(two_lanes.ticks > cand.ticks);
  validate(9, 2, jobs, two_lanes);
  SubdivisionJob uneven[3] = {{WorkKind::Voice, 17, 17, 0}, {WorkKind::Voice, 17, 17, 0},
                              {WorkKind::Mix, 17 * 2 * kMixVoiceBlockTickCost, 17, 2}};
  const SubdivisionBatchResult odd = schedule_subdivision_batch(uneven, 3, 3, ScheduleKind::Subdivision);
  validate(3, 3, uneven, odd);
  int mix_entries = 0;
  for (const SubjobLedgerEntry& e : odd.ledger)
    if (e.kind == WorkKind::Mix) {
      ++mix_entries;
      CHECK(e.block_count == 3 || e.block_count == 2);
    }
  CHECK(mix_entries == 6);
}

struct UiRun {
  int frames = 0, raises = 0;
  bool raised = false;
};

UiRun run_guarded_ui(uint32_t start_ms, int block_ms, int frame_cpu_ms, bool helpers_starve_ui) {
  twill::UiStallGuard guard;
  UiRun run;
  int work_left = 0;
  for (uint32_t elapsed = 0; elapsed < 10000; ++elapsed) {
    const uint32_t now = start_ms + elapsed;
    if (work_left == 0) {
      guard.frame_started(now, [&] { run.raised = false; });
      work_left = frame_cpu_ms;
      ++run.frames;
    }
    if (elapsed % uint32_t(block_ms) == 0)
      guard.audio_block([&] { return now; }, [&] {
        if (!run.raised) ++run.raises;
        run.raised = true;
      });
    if (run.raised || !helpers_starve_ui) --work_left;
  }
  return run;
}

void test_ui_stall_guard() {
  for (const int block_ms : {11, 21, 25}) {
    const UiRun starved = run_guarded_ui(5000, block_ms, 20, true);
    CHECK(starved.frames >= 100);
    CHECK(starved.raises <= starved.frames);
  }
  CHECK(run_guarded_ui(5000, 21, 33, false).raises == 0);
  CHECK(run_guarded_ui(0xffffffffu - 4000, 21, 33, false).raises == 0);
  CHECK(run_guarded_ui(0xffffffffu - 4000, 21, 20, true).frames >= 100);

  twill::UiStallGuard guard;
  bool raised = false;
  const auto lower = [&] { raised = false; };
  guard.frame_started(1000, lower);
  guard.audio_block([] { return 2000u; }, [&] {
    guard.frame_started(2000, lower);
    raised = true;
  });
  CHECK(raised);
  guard.frame_started(2020, lower);
  CHECK(!raised);

  const auto raise = [&] { raised = true; };
  guard.audio_block([] { return 2100u; }, raise);
  guard.frame_started(2110, [&] {
    guard.audio_block([] { return 2170u; }, raise);
    raised = false;
  });
  guard.audio_block([] { return 2191u; }, raise);
  CHECK(raised);

  guard.frame_started(2200, [&] {
    raised = false;
    guard.audio_block([] { return 2260u; }, raise);
  });
  CHECK(raised);
  guard.frame_started(2270, lower);
  CHECK(!raised);
}

void test_ui_blocked_audio_yields() {
  for (const uint32_t start : {3000u, 0xffffffffu - 100}) {
    twill::UiStallGuard guard;
    const auto yields = [&](uint32_t after_ms, bool behind) {
      return guard.yield_before_block([=] { return start + after_ms; }, behind);
    };
    guard.frame_started(start, [] {});
    CHECK(!yields(150, true));
    CHECK(yields(250, true));
    CHECK(yields(271, true));
    CHECK(!yields(271, false));
    guard.frame_started(start + 280, [] {});
    CHECK(!yields(292, true));
  }
}

void test_safe_slot_queue() {
  twill::SafeSlotQueue<3> q;
  size_t slot = 0;
  CHECK(q.free_slots() == 3 && q.ready() == 0);
  for (size_t i = 0; i < 3; ++i) {
    CHECK(q.try_acquire_write(slot));
    CHECK(slot == i);
    q.commit_write();
  }
  CHECK(!q.try_acquire_write(slot));
  CHECK(q.ready() == 3 && q.free_slots() == 0);
  for (size_t i = 0; i < 3; ++i) {
    CHECK(q.try_acquire_read(slot));
    CHECK(slot == i);
    q.release_read();
  }
  CHECK(!q.try_acquire_read(slot));
  CHECK(q.ready() == 0 && q.free_slots() == 3);
  CHECK(q.try_acquire_write(slot));
  CHECK(slot == 0);
  q.commit_write();
  CHECK(q.try_acquire_read(slot));
  CHECK(slot == 0);
  q.release_read();
  q.reset();
  CHECK(q.free_slots() == 3 && q.ready() == 0);
}

void test_worker_wake_after_idle() {
  twill::Project p = make_project();
  p.tracks[0].macro.engine = 8;
  p.tracks[0].voices = 3;
  p.clips[0].notes = {note_at(0, 48, 2 * Q), note_at(Q, 55, 2 * Q), note_at(2 * Q, 60, Q)};
  twill::Engine reference(16), helped(16);
  helped.start_workers(2, nullptr, nullptr, true);
  reference.submit(twill::build_snapshot(p, 8, 1));
  helped.submit(twill::build_snapshot(p, 8, 1));
  reference.play();
  helped.play();
  constexpr int blocks = 24;
  constexpr int block = 512;
  std::vector<float> expected(blocks * block * 2), actual(blocks * block * 2);
  for (int i = 0; i < blocks; ++i) {
    reference.render(expected.data() + i * block * 2, block);
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    helped.render(actual.data() + i * block * 2, block);
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  CHECK(expected == actual);
  double energy = 0;
  for (float x : expected) energy += double(x) * x;
  CHECK(energy > 0.01);
}

void test_subdivision_worker_plan() {
  twill::Project p;
  p.tempo = 120;
  for (int i = 0; i < 2; ++i) {
    twill::Track t;
    t.macro.engine = 8;
    t.voices = 1;
    t.level = 0.1f;
    p.tracks.push_back(t);
  }
  twill::Engine reference(8);
  reference.start_workers(0, nullptr, nullptr, true);
  reference.submit(twill::build_snapshot(p, 8, 1));
  for (int track = 0; track < 2; ++track) reference.live_note(track, uint8_t(60 + track * 4), 100);
  twill::Engine helped(8);
  helped.start_workers(2, nullptr, nullptr, true);
  helped.submit(twill::build_snapshot(p, 8, 1));
  for (int track = 0; track < 2; ++track) helped.live_note(track, uint8_t(60 + track * 4), 100);
  std::vector<float> expected(768 * 2), actual(768 * 2);
  reference.render(expected.data(), 768);
  helped.render(actual.data(), 768);
  CHECK(expected == actual);
  double energy = 0;
  for (float x : expected) energy += double(x) * x;
  CHECK(energy > 0.01);
}

void test_worker_cpu_cap() {
#if defined(__linux__)
  cpu_set_t original;
  if (sched_getaffinity(0, sizeof original, &original) != 0) return;
  int first = -1;
  int second = -1;
  for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
    if (!CPU_ISSET(cpu, &original)) continue;
    if (first < 0) first = cpu;
    else {
      second = cpu;
      break;
    }
  }
  if (first < 0) return;
  cpu_set_t one;
  CPU_ZERO(&one);
  CPU_SET(first, &one);
  CHECK(sched_setaffinity(0, sizeof one, &one) == 0);
  {
    twill::Engine single(8);
    single.start_workers(3, [](bool) {}, nullptr, false);
    CHECK(single.workers() == 0);
  }
  if (second >= 0) {
    cpu_set_t two;
    CPU_ZERO(&two);
    CPU_SET(first, &two);
    CPU_SET(second, &two);
    CHECK(sched_setaffinity(0, sizeof two, &two) == 0);
    {
      twill::Engine pair(8);
      pair.start_workers(3, [](bool) {}, nullptr, false);
      CHECK(pair.workers() == 1);
    }
  }
  CHECK(sched_setaffinity(0, sizeof original, &original) == 0);
#endif
}

void test_worker_threads_same_output() {
  twill::NullPlatform pl;
  twill::App app{pl};
  app.start();
  twill::Project song = app.project();
  for (size_t t = 0; t < song.tracks.size(); ++t) song.tracks[t].send_reverb = song.tracks[t].send_delay = 0.2f;
  const size_t n = song.tracks.size();
  for (size_t t = 0; t < n; ++t)
    if (song.tracks[t].name == "Chords" || song.tracks[t].name == "Pad") song.tracks.push_back(song.tracks[t]);
  song.loop = true;
  auto render = [&](int threads, int block, bool batch = false) {
    twill::Engine e(32);
    e.start_workers(threads, nullptr, nullptr, batch);
    e.submit(twill::build_snapshot(song, 8, 1));
    e.play();
    std::vector<float> out(size_t(48000 * 6) * 2);
    for (size_t pos = 0; pos < out.size() / 2; pos += size_t(block)) {
      const int k = int(std::min<size_t>(size_t(block), out.size() / 2 - pos));
      e.render(&out[pos * 2], k);
    }
    return out;
  };
  const std::vector<float> alone = render(0, 256);
  double energy = 0;
  for (float x : alone) energy += double(x) * x;
  CHECK(energy > 1);
  for (int threads : {1, 3})
    for (int block : {256, 700}) {
      const std::vector<float> got = render(threads, block);
      size_t diff = 0;
      for (size_t i = 0; i < got.size(); ++i) diff += got[i] != alone[i];
      CHECK_MSG(diff == 0, "%d threads, %d-frame blocks: %zu samples differ", threads, block, diff);
    }
  CHECK(render(0, 1024, true) == alone);
  CHECK(render(0, 701, true) == alone);
  CHECK(render(2, 1024, true) == alone);
  CHECK(render(2, 701, true) == alone);
  const std::vector<float> again = render(0, 256);
  size_t diff = 0;
  for (size_t i = 0; i < again.size(); ++i) diff += again[i] != alone[i];
  size_t first = 0;
  while (first < again.size() && again[first] == alone[first]) ++first;
  CHECK_MSG(diff == 0, "no threads, again: %zu samples differ, the first at frame %zu (%g vs %g)", diff, first / 2,
            first < again.size() ? again[first] : 0.0f, first < again.size() ? alone[first] : 0.0f);
}

// The delay: the first echo centred, then left, right, left..., as far apart as the width says, each
// at the same power whatever the width. 120 BPM at 1/4: an echo every 24000 samples.
void test_delay_width() {
  auto echoes = [](float width) {
    twill::Effects fx;
    twill::MixSettings m;
    m.delay_time = 5 / 8.0f;
    m.delay_feedback = 0.5f;
    m.delay_width = width;
    const int n = 256, frames = 24000 * 4 + 1000;
    std::vector<float> in(2 * n), none(2 * n, 0.0f), out(2 * n), all;
    for (int b = 0; b * n < frames; ++b) {
      for (int i = 0; i < n; ++i) in[size_t(2 * i)] = in[size_t(2 * i + 1)] = b * n + i < 48 ? 0.5f : 0;
      std::fill(out.begin(), out.end(), 0.0f);
      fx.process(m, 120, none.data(), in.data(), none.data(), out.data(), n);
      all.insert(all.end(), out.begin(), out.end());
    }
    std::vector<std::pair<double, double>> e;  // each echo's energy, left and right
    for (int k = 1; k <= 4; ++k) {
      double l = 0, r = 0;
      for (int i = k * 24000 - 50; i < k * 24000 + 600; ++i) {
        l += double(all[size_t(2 * i)]) * all[size_t(2 * i)];
        r += double(all[size_t(2 * i + 1)]) * all[size_t(2 * i + 1)];
      }
      e.push_back({l, r});
    }
    return e;
  };
  const auto hard = echoes(1), half = echoes(0.5f), mono = echoes(0);
  for (const auto* e : {&hard, &half, &mono})
    CHECK_MSG(std::fabs((*e)[0].first - (*e)[0].second) < 1e-6 * (*e)[0].first, "first echo %g, %g", (*e)[0].first, (*e)[0].second);
  CHECK(hard[1].second < 1e-9 * hard[1].first && hard[2].first < 1e-9 * hard[2].second);  // left, then right
  CHECK(half[1].first > 2 * half[1].second && half[2].second > 2 * half[2].first && half[1].second > 0);
  for (int k = 1; k < 4; ++k) {
    CHECK_MSG(std::fabs(mono[size_t(k)].first - mono[size_t(k)].second) < 1e-6 * mono[size_t(k)].first, "mono echo %d", k);
    const double ph = hard[size_t(k)].first + hard[size_t(k)].second, pm = mono[size_t(k)].first + mono[size_t(k)].second;
    CHECK_MSG(std::fabs(ph - pm) < 1e-3 * ph, "echo %d power %g at width 1, %g at 0", k, ph, pm);
  }
}

// The delay's times run from 1/32 to a bar (3 beats in 3/4); songs saved with the seven older
// times (1/16 to 1/2) keep theirs, lanes included.
void test_delay_divisions() {
  CHECK(std::string(twill::delay_division_name(0)) == "1/32" && std::string(twill::delay_division_name(8)) == "1 bar");
  auto first_echo = [](float time, float bar_beats) {
    twill::Effects fx;
    twill::MixSettings m;
    m.delay_time = time;
    m.delay_feedback = 0;
    const int n = 256;
    std::vector<float> in(2 * n), none(2 * n, 0.0f), out(2 * n);
    for (int b = 0; b * n < 48000 * 3; ++b) {
      for (int i = 0; i < n; ++i) in[size_t(2 * i)] = in[size_t(2 * i + 1)] = b * n + i < 48 ? 0.5f : 0;
      std::fill(out.begin(), out.end(), 0.0f);
      fx.process(m, 120, none.data(), in.data(), none.data(), out.data(), n, bar_beats);
      for (int i = 0; i < n; ++i)
        if (b * n + i > 48 && std::fabs(out[size_t(2 * i)]) > 0.01f) return b * n + i;
    }
    return -1;
  };
  CHECK_MSG(std::abs(first_echo(0, 4) - 3000) < 5, "1/32 at %d", first_echo(0, 4));          // an eighth of a beat
  CHECK_MSG(std::abs(first_echo(1, 3) - 72000) < 5, "a bar of 3/4 at %d", first_echo(1, 3));  // three beats
  // An older song: 1/4 was 4/6 of the range then; a lane at 1/2 was 1.
  twill::Project p = make_project();
  p.mix.delay_time = 4 / 6.0f;
  twill::Lane lane;
  lane.param = twill::kParamDelayTime;
  lane.set_point(0, 1);
  p.clips[0].lanes = {lane};
  std::vector<uint8_t> bytes = twill::save_project(p);
  bool patched = false;
  for (size_t i = 0; i + 10 < bytes.size() && !patched; ++i)
    if (std::memcmp(&bytes[i], "PROJ", 4) == 0) bytes[i + 8] = 8, bytes[i + 9] = 0, patched = true;  // version 8
  twill::Project got;
  std::string err;
  CHECK(patched && twill::load_project(bytes.data(), bytes.size(), got, err));
  CHECK_MSG(std::string(twill::delay_division_name(twill::delay_division(got.mix.delay_time))) == "1/4", "%g", got.mix.delay_time);
  CHECK(!got.clips.empty() && !got.clips[0].lanes.empty() &&
        std::string(twill::delay_division_name(twill::delay_division(got.clips[0].lanes[0].points[0].value))) == "1/2");
}

// A kit drum's own sends: pad 1 to the delay echoes with the track's sends at zero, pad 2 stays dry,
// and the setting is kept in the file.
void test_kit_slot_sends() {
  auto click = std::make_shared<twill::SampleData>();
  click->set_from_float(std::vector<float>(960, 0.5f), 2);
  SamplerFixture f(click);
  twill::Track& t = f.p.tracks[0];
  t.sampler.mode = twill::SamplerMode::Kit;
  t.sampler.kit[0].sample = t.sampler.kit[1].sample = "test.wav";
  t.tone.attack = 0;
  f.p.mix.delay_time = 5 / 8.0f;  // 1/4: 24000 samples at 120 BPM
  f.p.mix.delay_feedback = 0;
  auto energy = [](const std::vector<float>& o, int from, int to) {
    double e = 0;
    for (int i = from; i < to; ++i) e += double(o[size_t(2 * i)]) * o[size_t(2 * i)] + double(o[size_t(2 * i + 1)]) * o[size_t(2 * i + 1)];
    return e;
  };
  t.sampler.kit[0].send_delay = 1;
  f.p.clips[0].notes = {note_at(0, twill::kKitFirstNote, Q / 8)};
  std::vector<float> out = f.render(1.0f);
  CHECK_MSG(energy(out, 24000, 24500) > 1, "pad 1's echo %.4f", energy(out, 24000, 24500));
  f.p.clips[0].notes = {note_at(0, twill::kKitFirstNote + 1, Q / 8)};
  out = f.render(1.0f);
  CHECK_MSG(energy(out, 1000, 48000) == 0, "pad 2, dry: %.6f after the hit", energy(out, 1000, 48000));
  // Kept in the file, and an old file's pads have none.
  t.sampler.kit[3].send_reverb = 0.25f;
  twill::Project q;
  std::string err;
  const std::vector<uint8_t> bytes = twill::save_project(f.p);
  CHECK(twill::load_project(bytes.data(), bytes.size(), q, err));
  CHECK(q.tracks[0].sampler.kit[0].send_delay == 1 && q.tracks[0].sampler.kit[3].send_reverb == 0.25f);
  CHECK(q.tracks[0].sampler.kit[1].send_delay == 0 && q.tracks[0].sampler.kit[1].send_chorus == 0);
}

void test_drum_sends_stay_with_the_drum() {
  auto click = std::make_shared<twill::SampleData>();
  click->set_from_float(std::vector<float>(960, 0.5f), 2);
  for (twill::InstrumentType next : {twill::InstrumentType::Macro, twill::InstrumentType::Wave}) {
    twill::Project p = make_project(2);
    p.mix.delay_time = 5 / 8.0f;
    p.mix.delay_feedback = 0;
    twill::Track& drums = p.tracks[0];
    drums.instrument = twill::InstrumentType::Sampler;
    drums.sampler.mode = twill::SamplerMode::Kit;
    drums.sampler.kit[0].sample = "test.wav";
    drums.sampler.kit[0].send_delay = 1;
    p.tracks[1].instrument = next;
    p.tracks[1].tone.amp_mode = 1;
    p.tracks[1].tone.release = 0;
    p.clips[0].notes = {note_at(0, twill::kKitFirstNote, Q / 8)};
    p.clips[1].notes = {note_at(3 * Q, 60, Q / 8)};
    twill::Engine e(1);
    e.submit(twill::build_snapshot(p, 16, 1, [&](const std::string&) { return click.get(); }));
    e.play();
    std::vector<float> out(size_t(2.4 * kRate) * 2);
    for (size_t pos = 0; pos < out.size() / 2; pos += 256)
      e.render(&out[pos * 2], int(std::min<size_t>(256, out.size() / 2 - pos)));
    auto peak = [&](int from, int to) {
      float loudest = 0;
      for (int i = 2 * from; i < 2 * to; ++i) loudest = std::max(loudest, std::fabs(out[size_t(i)]));
      return loudest;
    };
    CHECK(peak(24000, 25000) > 0.05f);
    CHECK(peak(72000, 75000) > 0.05f);
    CHECK_MSG(peak(96000, 99000) < 1e-3f, "instrument %d: echo %.4f", int(next), peak(96000, 99000));
  }
}

// Lanes for the effects and the master, on any track: here a second track's clip (with no notes)
// moves the delay from 1/4 to 1/2, and the master level fades out.
void test_effect_automation() {
  auto click = std::make_shared<twill::SampleData>();
  click->set_from_float(std::vector<float>(960, 0.5f), 2);
  SamplerFixture f(click);
  f.p.tracks[0].send_delay = 1;
  f.p.mix.delay_time = 5 / 8.0f;  // 1/4: 24000 samples at 120 BPM
  f.p.mix.delay_feedback = 0;
  f.p.clips[0].notes = {note_at(0, 60, Q / 8), note_at(4 * Q, 60, Q / 8)};
  twill::Track other;
  f.p.tracks.push_back(other);
  twill::Clip& c = f.p.add_clip(1, 16 * Q);
  f.p.tracks[1].arrangement.push_back(twill::Placement{0, c.id, 0, 16 * Q});
  twill::Lane delay;
  delay.param = twill::kParamDelayTime;
  delay.set_point(0, 7 / 8.0f);  // 1/2
  twill::Lane fade;
  fade.param = twill::kParamMasterLevel;
  fade.set_point(0, 1);
  fade.set_point(2 * Q, 1);
  fade.set_point(3 * Q, 0);
  c.lanes = {delay, fade};
  CHECK(twill::automatable_params(twill::InstrumentType::Macro).back() == twill::kParamMasterLevel);
  auto energy = [](const std::vector<float>& o, int from, int to) {
    double e = 0;
    for (int i = from; i < to; ++i) e += double(o[size_t(2 * i)]) * o[size_t(2 * i)];
    return e;
  };
  const std::vector<float> out = f.render(2.5f);
  CHECK_MSG(energy(out, 23800, 24600) < 1e-6, "echo at 1/4: %.4f", energy(out, 23800, 24600));
  CHECK_MSG(energy(out, 48000, 48500) > 0.1, "echo at 1/2: %.4f", energy(out, 48000, 48500));
  // Faded out by beat 3: the second click, on beat 4, is silent.
  CHECK_MSG(energy(out, 96000, 97000) < 1e-9, "after the fade: %.6f", energy(out, 96000, 97000));
}

// --- MIDI -----------------------------------------------------------------------------------

void test_midi_parser() {
  twill::MidiParser p;
  std::vector<twill::MidiMessage> out;
  // Note on, then two more under running status, with a clock byte in the middle of one.
  const uint8_t bytes[] = {0x91, 60, 100, 62, 0xF8, 90, 64, 0, 0xF0, 1, 2, 3, 0xF7, 0xC2, 5, 0xB0, 7, 99};
  p.feed(bytes, sizeof bytes, out);
  CHECK(out.size() == 6);
  if (out.size() == 6) {
    CHECK(out[0].is_note_on() && out[0].channel() == 1 && out[0].data1 == 60 && out[0].data2 == 100);
    CHECK(out[1].status == 0xF8);
    CHECK(out[2].is_note_on() && out[2].data1 == 62 && out[2].data2 == 90);
    CHECK(out[3].is_note_off() && out[3].data1 == 64);  // velocity 0
    CHECK(out[4].type() == 0xC0 && out[4].data1 == 5 && out[4].size() == 2);
    CHECK(out[5].type() == 0xB0 && out[5].data1 == 7 && out[5].data2 == 99);
  }
  // A message split across two feeds.
  out.clear();
  const uint8_t a[] = {0x80, 60}, b[] = {0};
  p.feed(a, 2, out);
  CHECK(out.empty());
  p.feed(b, 1, out);
  CHECK(out.size() == 1 && out[0].is_note_off());
}

// MIDI out events, without the anchors, as (sample, message).
std::vector<std::pair<uint64_t, twill::MidiMessage>> drain_midi(twill::Engine& e) {
  std::vector<std::pair<uint64_t, twill::MidiMessage>> got;
  twill::Engine::MidiEvent ev;
  while (e.pop_midi_out(ev))
    if (ev.kind != twill::Engine::MidiEvent::Anchor) got.push_back({ev.sample, ev.m});
  return got;
}

void test_midi_out_track() {
  twill::Project p = make_project();  // 120 BPM: a beat is 24000 samples
  p.tracks[0].instrument = twill::InstrumentType::MidiOut;
  p.tracks[0].midi_channel = 4;
  p.clips[0].notes = {note_at(0, 60, Q / 2), note_at(Q, 64, Q / 2)};
  twill::Engine e(16);
  e.submit(twill::build_snapshot(p, 16, 1));
  e.play();
  std::vector<float> buf(512);
  std::vector<std::pair<uint64_t, twill::MidiMessage>> got;
  for (int b = 0; b < 200; ++b) {  // a little over a second
    e.render(buf.data(), 256);
    for (auto& x : drain_midi(e)) got.push_back(x);
  }
  CHECK(got.size() == 4);
  if (got.size() == 4) {
    // Stamped to the sample: on at 0, off half a beat later, the next on a beat in.
    CHECK(got[0].second.status == 0x94 && got[0].second.data1 == 60 && got[0].first == 0);
    CHECK_MSG(got[1].second.status == 0x84 && got[1].first == 12000, "note off at %llu", (unsigned long long)got[1].first);
    CHECK_MSG(got[2].second.status == 0x94 && got[2].second.data1 == 64 && got[2].first == 24000,
              "second note at %llu", (unsigned long long)got[2].first);
  }
  // A note still sounding when the transport stops gets its note off at once.
  e.locate(0);
  e.play();
  e.render(buf.data(), 256);
  e.stop();
  e.render(buf.data(), 256);
  int ons = 0, offs = 0;
  for (auto& x : drain_midi(e)) (x.second.is_note_on() ? ons : offs) += 1;
  CHECK(ons == 1 && offs == 1);
}

// Controller lanes on a MIDI Out track send a CC when the lane's value changes; a note's lock sends
// its value just before the note and holds it until the note ends.
void test_midi_out_cc() {
  twill::Project p = make_project();  // 120 BPM: a beat is 24000 samples
  twill::Track& t = p.tracks[0];
  t.instrument = twill::InstrumentType::MidiOut;
  t.midi_channel = 2;
  t.midi_cc[0] = 74;
  t.midi_cc[1] = 1;
  twill::Lane lane;
  lane.param = twill::kParamMidiCcA;
  lane.set_point(0, 0);
  lane.set_point(4 * Q, 127);  // a ramp over two seconds
  p.clips[0].lanes.push_back(lane);
  twill::Note n = note_at(2 * Q, 60, Q);
  n.set_lock(twill::kParamMidiCcA, 10);
  n.set_lock(twill::kParamMidiCcB, 99);
  p.clips[0].notes = {n};
  twill::Engine e(16);
  e.submit(twill::build_snapshot(p, 16, 1));
  e.play();
  std::vector<float> buf(512);
  std::vector<std::pair<uint64_t, twill::MidiMessage>> got;
  for (int b = 0; b < 400; ++b) {  // about two seconds
    e.render(buf.data(), 256);
    for (auto& x : drain_midi(e)) got.push_back(x);
  }
  std::vector<std::pair<uint64_t, int>> a;  // CC 74
  int b_count = 0;
  bool b_before_note = false;
  for (size_t i = 0; i < got.size(); ++i) {
    const twill::MidiMessage& m = got[i].second;
    if (m.type() == 0xB0) {
      CHECK(m.channel() == 2);
      if (m.data1 == 74) a.push_back({got[i].first, m.data2});
      if (m.data1 == 1) {
        ++b_count;
        CHECK(m.data2 == 99);
        b_before_note = i + 1 < got.size() && got[i + 1].second.is_note_on();
      }
    }
  }
  CHECK(b_count == 1);  // no lane on CC B: only the lock's value
  CHECK(b_before_note);
  CHECK(!a.empty() && a.front().first == 0 && a.front().second == 0);
  // Rising, one message per new value, except under the note (beat 2 to 3): the lock's 10 holds.
  bool rising_outside = true, lock_held = true;
  for (size_t i = 1; i < a.size(); ++i) {
    const bool under_note = a[i].first >= 48000 && a[i].first < 72000;
    if (under_note) lock_held = lock_held && a[i].second == 10;
    else if (a[i - 1].first < 48000 || a[i - 1].first >= 72000) rising_outside = rising_outside && a[i].second > a[i - 1].second;
  }
  CHECK(rising_outside);
  CHECK(lock_held);
  // One message per new value (the ramp less the quarter the note covers), not one per block.
  CHECK_MSG(a.size() > 90 && a.size() < 110, "%zu CC messages", a.size());
}

// The clock follower on its own: the tempo from jittery pulses, a tempo change, song position.
void test_clock_follower() {
  twill::ClockFollower f;
  int64_t t = 1000000;
  uint32_t rng = 7;
  auto pulses = [&](int n, double bpm) {
    const double every = 60e6 / (bpm * 24);
    for (int i = 0; i < n; ++i) {
      rng = rng * 1664525u + 1013904223u;
      twill::MidiMessage m{0xF8, 0, 0};
      m.time_us = t + int64_t((rng >> 8) % 2000) - 1000;  // +-1 ms of jitter
      f.feed(m);
      t += int64_t(every);
    }
  };
  twill::MidiMessage spp{0xF2, 8, 1};  // sixteenth 136: bar 9 in 4/4
  twill::ClockFollower::Action a = f.feed(spp);
  CHECK(a.kind == twill::ClockFollower::Action::Locate && a.position == 136 * Q / 4);
  pulses(96, 128);
  CHECK_MSG(f.has_tempo() && std::fabs(f.bpm() - 128) < 0.3, "%.2f BPM", f.bpm());
  pulses(48, 90);  // two beats after a change
  CHECK_MSG(std::fabs(f.bpm() - 90) < 0.5, "after the change: %.2f BPM", f.bpm());
  twill::MidiMessage cont{0xFB, 0, 0};
  CHECK(f.feed(cont).kind == twill::ClockFollower::Action::None);  // waits for the next pulse
  twill::MidiMessage clock{0xF8, 0, 0};
  clock.time_us = t;
  a = f.feed(clock);
  CHECK(a.kind == twill::ClockFollower::Action::Play && !a.from_start && f.running());
  CHECK(f.feed(twill::MidiMessage{0xFC, 0, 0}).kind == twill::ClockFollower::Action::Stop);
}

// The sender holds each event until its audio reaches the speaker: the callback's time, plus the
// event's place in it, plus the latency.
void test_midi_sender_timing() {
  twill::Project p = make_project();
  p.tracks[0].instrument = twill::InstrumentType::MidiOut;
  p.clips[0].notes = {note_at(0, 60, Q / 2)};  // on at sample 0
  twill::Engine e(16);
  e.submit(twill::build_snapshot(p, 16, 1));
  e.play();
  twill::NullPlatform::FakeMidi port;
  twill::MidiSender sender(e, &port);
  sender.set_latency_us(10000);
  std::vector<float> buf(512);
  const int64_t before = twill::MidiSender::now_us();
  e.render(buf.data(), 256);
  const int64_t after = twill::MidiSender::now_us();
  sender.pump(before + 9000);  // before the note's audio reaches the speaker
  CHECK(port.sent.empty());
  sender.pump(after + 10001);
  CHECK(port.sent.size() == 1 && port.sent[0].is_note_on());
  // (Later events follow the same mapping; the engine tests check their sample stamps. Rendering
  // more here would run faster than real time, which the sender rightly treats as a stall.)
}

// The sender's own thread, with audio rendered at real-time pace on another: every note goes out.
void test_midi_sender_thread() {
#ifdef __EMSCRIPTEN__
  return;  // no threads in the web build (and no MIDI yet)
#endif
  twill::Project p = make_project();
  p.tracks[0].instrument = twill::InstrumentType::MidiOut;
  p.clips[0].notes = {note_at(0, 60, Q / 8), note_at(Q / 4, 62, Q / 8)};  // 0 and 125 ms
  twill::Engine e(16);
  e.submit(twill::build_snapshot(p, 16, 1));
  e.play();
  twill::NullPlatform::FakeMidi port;
  {
    twill::MidiSender sender(e, &port);
    sender.set_latency_us(10000);
    sender.start_thread();
    std::vector<float> buf(512);
    const auto t0 = std::chrono::steady_clock::now();
    for (int b = 0; b < 60; ++b) {  // 320 ms of audio, one block every 5.33 ms
      e.render(buf.data(), 256);
      std::this_thread::sleep_until(t0 + std::chrono::microseconds((b + 1) * 5333));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
  }  // the sender stops here
  int ons = 0, offs = 0;
  for (const twill::MidiMessage& m : port.sent) (m.is_note_on() ? ons : offs) += 1;
  CHECK_MSG(ons == 2 && offs == 2, "%d note ons, %d note offs", ons, offs);
}

void test_midi_clock_out() {
  twill::Project p = make_project();  // 120 BPM: a clock every 1000 samples
  p.midi_clock = twill::MidiClock::Send;
  twill::Engine e(16);
  e.submit(twill::build_snapshot(p, 16, 1));
  std::vector<float> buf(2 * 300);
  e.render(buf.data(), 100);  // stopped: nothing
  CHECK(drain_midi(e).empty());
  e.play();
  for (int b = 0; b < 40; ++b) e.render(buf.data(), 300);  // odd-sized blocks, 0.25 s
  e.stop();
  e.render(buf.data(), 300);
  auto got = drain_midi(e);
  CHECK(!got.empty() && got.front().second.status == 0xFA && got.front().first == 100);
  CHECK(!got.empty() && got.back().second.status == 0xFC);
  std::vector<uint64_t> clocks;
  for (auto& x : got)
    if (x.second.status == 0xF8) clocks.push_back(x.first);
  CHECK_MSG(clocks.size() == 12, "%zu clocks", clocks.size());
  for (size_t i = 0; i < clocks.size(); ++i)
    CHECK_MSG(clocks[i] == 100 + 1000 * i, "clock %zu at %llu", i, (unsigned long long)clocks[i]);
}

void test_live_notes() {
  twill::Project p = make_project();
  p.tracks[0].tone.amp_mode = 1;  // the ADSR, so the note holds while the key is down
  p.tracks[0].tone.release = 0.2f;
  twill::Engine e(16);
  e.submit(twill::build_snapshot(p, 16, 1));
  std::vector<float> buf(512);
  auto peak = [&](int blocks) {
    float pk = 0;
    for (int b = 0; b < blocks; ++b) {
      e.render(buf.data(), 256);
      for (float v : buf) pk = std::max(pk, std::fabs(v));
    }
    return pk;
  };
  CHECK(peak(4) == 0);
  e.live_note(0, 60, 110);
  CHECK(peak(20) > 0.05f);
  CHECK(peak(200) > 0.05f);  // still held, a second later
  e.live_note(0, 60, 0);
  peak(100);
  CHECK(peak(20) < 1e-3f);  // released
}

// --- UI: scripted button presses on the null platform (design §10) ------------------------

// The song the UI tests drive: the demo song as it was until 2026-11-15 (Kick, Snare and Hats
// tracks, then Bass, Chords, Lead, Pluck and Pad), kept fixed so the tests don't depend on the demo.
namespace ui_test_song {
using namespace twill;
namespace {

constexpr Tick Q = kTicksPerQuarter, S = Q / 4, BAR = 4 * Q;

struct Builder {
  Project& p;

  int track(const char* name, int engine, int voices, float level, float pan = 0) {
    Track t;
    t.name = name;
    t.macro.engine = engine;
    t.voices = voices;
    t.level = level;
    t.pan = pan;
    t.colour = uint32_t(p.tracks.size() % 8);
    p.tracks.push_back(t);
    return int(p.tracks.size()) - 1;
  }

  // A clip on `track`, placed at `at` for `placed` ticks (looping the clip if longer).
  Clip& clip(int track, Tick length, Tick at, Tick placed) {
    Clip& c = p.add_clip(track, length);
    p.tracks[size_t(track)].arrangement.push_back(Placement{at, c.id, 0, placed});
    return c;
  }

  static void note(Clip& c, Tick start, int pitch, Tick length, int velocity = 100, bool glide = false) {
    Note n;
    n.id = c.next_note_id++;
    n.start = start;
    n.pitch = uint8_t(pitch);
    n.length = length;
    n.velocity = uint8_t(velocity);
    n.glide = glide;
    c.notes.push_back(n);
  }
};

}  // namespace

Project make() {
  Project p;
  p.name = "Demo";  // the tests rename it to "Eemo"
  p.tempo = 112;
  p.key = 0;
  p.scale = ScaleType::Minor;
  p.loop_start = 0;
  p.loop_end = 8 * BAR;
  Builder b{p};

  int kick = b.track("Kick", 21, 1, 0.9f);
  int snare = b.track("Snare", 22, 1, 0.6f, 0.1f);
  int hat = b.track("Hats", 23, 1, 0.35f, 0.25f);
  int bass = b.track("Bass", 8, 1, 0.7f);
  int chords = b.track("Chords", 13, 3, 0.35f, -0.2f);
  int lead = b.track("Lead", 11, 1, 0.45f, 0.15f);
  int pluck = b.track("Pluck", 19, 3, 0.35f, -0.35f);
  int pad = b.track("Pad", 6, 3, 0.25f, 0.3f);
  p.tracks[size_t(bass)].macro.decay = 0.35f;
  p.tracks[size_t(pad)].macro.timbre = 0.3f;

  Clip& k = b.clip(kick, BAR, 0, 8 * BAR);
  for (Tick t : {Tick(0), Q, 2 * Q, 3 * Q, 3 * Q + 2 * S}) Builder::note(k, t, 36, S, t % Q ? 80 : 110);

  Clip& sn = b.clip(snare, BAR, 2 * BAR, 6 * BAR);
  Builder::note(sn, Q, 55, S);
  Builder::note(sn, 3 * Q, 55, S);

  Clip& h = b.clip(hat, BAR, 0, 8 * BAR);
  for (int i = 0; i < 8; ++i) Builder::note(h, i * 2 * S, 72, S, i % 2 ? 70 : 105);

  // Two bars of bass in C minor, with a slide into the last note.
  Clip& bs = b.clip(bass, 2 * BAR, 0, 8 * BAR);
  const int line[][3] = {{0, 36, 3}, {3, 36, 1}, {6, 48, 2}, {10, 46, 2}, {12, 43, 4},
                         {16, 32, 3}, {19, 32, 1}, {22, 44, 2}, {26, 46, 2}, {28, 43, 2}, {30, 46, 2}};
  for (const auto& n : line) Builder::note(bs, n[0] * S, n[1], n[2] * S, 100, n[0] == 30);

  // Cm7, Abmaj7, Ebmaj7, Bb: one chord per bar.
  Clip& ch = b.clip(chords, 4 * BAR, 0, 8 * BAR);
  const int chord_notes[4][3] = {{60, 63, 67}, {60, 63, 68}, {62, 67, 70}, {62, 65, 70}};
  for (int bar = 0; bar < 4; ++bar)
    for (int pitch : chord_notes[bar]) {
      Builder::note(ch, bar * BAR, pitch, 2 * Q + S, 90);
      Builder::note(ch, bar * BAR + 3 * Q, pitch, Q - S, 70);
    }

  Clip& ld = b.clip(lead, 4 * BAR, 4 * BAR, 4 * BAR);
  const int melody[][3] = {{0, 72, 6}, {6, 75, 2}, {8, 79, 8}, {16, 77, 4}, {20, 75, 4},
                           {24, 74, 8}, {32, 72, 6}, {38, 70, 2}, {40, 67, 8}, {48, 70, 8},
                           {56, 72, 8}};
  for (const auto& n : melody) Builder::note(ld, n[0] * S, n[1], n[2] * S, 100, n[0] == 6 || n[0] == 38);

  Clip& pl = b.clip(pluck, BAR, 2 * BAR, 6 * BAR);
  const int arp[] = {72, 79, 75, 79, 84, 79, 75, 79};
  for (int i = 0; i < 8; ++i) Builder::note(pl, i * 2 * S, arp[i], S, i % 4 ? 75 : 100);

  Clip& pd = b.clip(pad, 4 * BAR, 0, 8 * BAR);
  for (int bar = 0; bar < 4; ++bar)
    for (int pitch : chord_notes[bar]) Builder::note(pd, bar * BAR, pitch - 12, BAR - S, 80);

  for (Clip& c : p.clips) c.sort();
  return p;
}

}  // namespace ui_test_song

struct UiDriver {
  twill::NullPlatform platform;
  twill::App app{platform};
  twill::Canvas canvas;
  explicit UiDriver(bool no_audio = false) {
    platform.audio_fails = no_audio;
    canvas.resize(1024, 768);
    // Start on the fixed test song, as if it had been autosaved.
    platform.write_file(twill::App::kAutosaveName, twill::save_project(ui_test_song::make()));
    app.start();
    step(0);
  }
  ~UiDriver() { app.stop(); }
  bool audio = false;  // run the engine as an audio device would, a frame's worth per step
  // One frame with `held` buttons down.
  void step(uint32_t held) {
    if (audio) {
      std::vector<float> buf(2 * 256);
      for (int i = 0; i < 3; ++i) app.engine().render(buf.data(), 256);  // 16 ms
    }
    platform.set_held(held);
    platform.advance_ms(16);
    twill::InputState in;
    platform.poll_input(in);
    app.frame(in, canvas);
    drawn = canvas.take_dirty();
  }
  std::vector<twill::Rect> drawn;
  bool drew_top_bar() const {
    return std::any_of(drawn.begin(), drawn.end(),
                       [&](const twill::Rect& r) { return r.y < app.content_rect().y; });
  }
  bool drew_content() const {
    return std::any_of(drawn.begin(), drawn.end(),
                       [&](const twill::Rect& r) { return !r.intersect(app.content_rect()).empty(); });
  }
  bool drew_hint_bar() const {
    return std::any_of(drawn.begin(), drawn.end(),
                       [&](const twill::Rect& r) { return r.bottom() > app.content_rect().bottom(); });
  }
  // The pointer: a click (or a finger's tap) at x, y; a drag from one place to another in `moves`
  // steps; the wheel turned by `notches` (positive: away from the user).
  void pointer(twill::PointerEvent::Type type, int x, int y, int button = 1, bool touch = false, int id = 0) {
    twill::PointerEvent e;
    e.type = type;
    e.source = touch ? twill::PointerEvent::Touch : twill::PointerEvent::Mouse;
    e.id = touch ? (id ? id : 1) : 0;
    e.button = button;
    e.x = x;
    e.y = y;
    platform.pointer.push_back(e);
  }
  void click(int x, int y, int button = 1) {
    pointer(twill::PointerEvent::Down, x, y, button);
    step(0);
    pointer(twill::PointerEvent::Up, x, y, button);
    step(0);
  }
  void click(const twill::Rect& r, int button = 1) { click(r.x + r.w / 2, r.y + r.h / 2, button); }
  void drag(int x0, int y0, int x1, int y1, int moves = 8, bool touch = false, bool shift = false) {
    pointer(twill::PointerEvent::Down, x0, y0, 1, touch);
    platform.pointer.back().shift = shift;
    step(0);
    for (int i = 1; i <= moves; ++i) {
      pointer(twill::PointerEvent::Move, x0 + (x1 - x0) * i / moves, y0 + (y1 - y0) * i / moves, 1, touch);
      step(0);
    }
    pointer(twill::PointerEvent::Up, x1, y1, 1, touch);
    step(0);
  }
  void wheel(int x, int y, float notches) {
    twill::PointerEvent e;
    e.type = twill::PointerEvent::Wheel;
    e.x = x;
    e.y = y;
    e.wheel_y = notches;
    platform.pointer.push_back(e);
    step(0);
  }
  void pause() { platform.advance_ms(500); }  // long enough that the next click is no double click
  // Press and release `buttons` (as a chord with `hold` held throughout).
  void tap(uint32_t buttons, uint32_t hold = 0) {
    step(hold);
    step(hold | buttons);
    step(hold);
  }
  void tap(uint32_t buttons, uint32_t hold, int times) {
    for (int i = 0; i < times; ++i) tap(buttons, hold);
  }
  // Moves the open panel's selection down to the row called `label`; false if there's none.
  bool go_to_row(const char* label) {
    for (int i = 0; i < 64; ++i) {
      const auto& f = app.inspector_fields();
      const int sel = app.inspector_selection();
      if (sel >= 0 && sel < int(f.size()) && f[size_t(sel)].label == label) return true;
      tap(twill::kDown);
    }
    return false;
  }
  // Frames until no preset is loading (they load on a thread; real time passes meanwhile).
  bool wait_for_loads() {
    std::string name;
    int done, total;
    for (int i = 0; i < 2000; ++i) {
      if (!app.loading_status(name, done, total)) {
        step(0);  // the frame that takes the result
        if (!app.loading_status(name, done, total)) return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      step(0);
    }
    return false;
  }
  const twill::Clip& clip() { return *app.open_clip(); }
  int notes_at(Tick start) {
    int n = 0;
    for (const twill::Note& note : clip().notes) n += note.start == start;
    return n;
  }
};

void test_ui_note_panel_start_length_snap() {
  UiDriver ui;
  ui.tap(twill::kRight, twill::kSelect);  // to the piano roll
  ui.tap(twill::kRight);               // an empty 1/16 cell
  ui.tap(twill::kA);                   // a 1/16 note at Q/4
  const Tick fine = Q / 4 / 8;
  auto note = [&]() -> const twill::Note* {
    for (const twill::Note& x : ui.clip().notes)
      if (x.start >= Q / 4 && x.start < Q / 2 && x.pitch == ui.clip().notes.back().pitch) return &x;
    return nullptr;
  };
  const uint8_t pitch = note() ? note()->pitch : 0;
  ui.tap(twill::kX);  // the note's settings: Velocity, Probability, Glide, Start, Length, Snap to grid
  CHECK(ui.app.inspector_open());
  for (int i = 0; i < 3; ++i) ui.tap(twill::kDown);
  ui.tap(twill::kRight);  // Start: an eighth of a step later
  ui.tap(twill::kDown);
  ui.tap(twill::kLeft);   // Length: an eighth of a step shorter
  const twill::Note* n = nullptr;
  for (const twill::Note& x : ui.clip().notes)
    if (x.pitch == pitch && x.start == Q / 4 + fine) n = &x;
  CHECK(n && n->length == Q / 4 - fine);
  ui.tap(twill::kDown);
  ui.tap(twill::kA);      // Snap to grid
  n = nullptr;
  for (const twill::Note& x : ui.clip().notes)
    if (x.pitch == pitch && x.start == Q / 4) n = &x;
  CHECK(n && n->length == Q / 4);
}

// An undo after a paste takes back the paste and nothing more, however the edit before it ended:
// a held A let go while Select was down (copying, or going into the clip) is still its own step.
void test_ui_undo_paste_alone() {
  // In the roll: add a note, its A let go only after Select is down.
  for (int flow = 0; flow < 3; ++flow) {
    UiDriver ui;
    ui.tap(twill::kRight, twill::kSelect);  // the Kick clip
    ui.tap(twill::kUp);                     // an empty row
    if (flow == 0) {
      ui.tap(twill::kA);
    } else if (flow == 1) {  // A still held for Select + Y
      ui.step(twill::kA);
      ui.step(twill::kA | twill::kSelect);
      ui.step(twill::kA | twill::kSelect | twill::kY);
      ui.step(twill::kSelect);
      ui.step(0);
    } else {  // Select down before A comes up
      ui.step(twill::kA);
      ui.step(twill::kA | twill::kSelect);
      ui.step(twill::kSelect);
      ui.step(0);
    }
    const size_t added = ui.clip().notes.size();
    ui.tap(twill::kA);                  // select it
    ui.tap(twill::kY, twill::kSelect);  // copy
    for (int i = 0; i < 6; ++i) ui.tap(twill::kRight);
    ui.tap(twill::kR, twill::kSelect);  // paste
    CHECK(ui.clip().notes.size() == added + 1);
    ui.tap(twill::kB, twill::kSelect);  // undo: the paste only
    CHECK_MSG(ui.clip().notes.size() == added, "flow %d: %zu notes after undo, %zu before the paste", flow,
              ui.clip().notes.size(), added);
  }
  // The arrangement: lengthen a clip (A held + Right), go into it, paste notes, undo.
  for (int flow = 0; flow < 2; ++flow) {
    UiDriver ui;
    const twill::Tick was = ui.app.project().tracks[0].arrangement.front().length;
    ui.step(twill::kA);
    ui.step(twill::kA | twill::kRight);
    ui.step(twill::kA);
    if (flow == 0) {  // A let go, then into the clip
      ui.step(0);
      ui.tap(twill::kRight, twill::kSelect);
    } else {  // into the clip with A still held
      ui.step(twill::kA | twill::kSelect);
      ui.step(twill::kA | twill::kSelect | twill::kRight);
      ui.step(twill::kSelect);
      ui.step(0);
    }
    const twill::Tick longer = ui.app.project().tracks[0].arrangement.front().length;
    CHECK(longer > was);
    CHECK(ui.app.view() == twill::App::View::PianoRoll);
    ui.tap(twill::kA);                  // select the note under the cursor
    ui.tap(twill::kY, twill::kSelect);  // copy
    ui.tap(twill::kUp);
    ui.tap(twill::kR, twill::kSelect);  // paste
    ui.tap(twill::kB, twill::kSelect);  // undo: the paste only
    CHECK_MSG(ui.app.project().tracks[0].arrangement.front().length == longer, "flow %d: the clip went back to %d ticks",
              flow, int(ui.app.project().tracks[0].arrangement.front().length));
  }
}

void test_ui_copy_paste() {
  UiDriver ui;
  // Roll: select the kicks on beats 1 and 2 (an area from the first cell to the fifth), copy,
  // and paste them a sixteenth later.
  ui.tap(twill::kRight, twill::kSelect);  // the Kick clip, cursor on its first note
  ui.step(twill::kY);
  for (int i = 0; i < 4; ++i) {
    ui.step(twill::kY | twill::kRight);
    ui.step(twill::kY);
  }
  ui.step(0);
  for (int i = 0; i < 4; ++i) ui.tap(twill::kLeft);
  ui.tap(twill::kY, twill::kSelect);  // copy
  CHECK(ui.app.note_clipboard().size() == 2);
  ui.tap(twill::kRight);
  const size_t before = ui.clip().notes.size();
  ui.tap(twill::kR, twill::kSelect);  // paste at the second sixteenth
  CHECK(ui.clip().notes.size() == before + 2);
  CHECK(ui.notes_at(Q / 4) == 1 && ui.notes_at(Q + Q / 4) == 1);
  ui.tap(twill::kB, twill::kSelect);  // one undo takes the whole paste back
  CHECK(ui.clip().notes.size() == before);

  // Arrangement: copy the Kick clip, paste it on the Snare track's empty first bar.
  ui.tap(twill::kLeft, twill::kSelect);  // back to the arrangement
  ui.tap(twill::kY, twill::kSelect);
  ui.tap(twill::kDown);
  ui.tap(twill::kR, twill::kSelect);
  const twill::Project& p = ui.app.project();
  CHECK(!p.tracks[1].arrangement.empty() && p.tracks[1].arrangement.front().start == 0);
  if (!p.tracks[1].arrangement.empty()) {
    const twill::Clip* pasted = p.find_clip(p.tracks[1].arrangement.front().clip_id);
    const twill::Clip* kick = p.find_clip(p.tracks[0].arrangement.front().clip_id);
    CHECK(pasted && kick && pasted != kick && pasted->notes.size() == kick->notes.size());
    CHECK(pasted && pasted->track == 1);
  }
}

void test_ui_roll_fine_nudge() {
  UiDriver ui;
  ui.tap(twill::kRight, twill::kSelect);  // to the piano roll
  ui.tap(twill::kRight);               // an empty 1/16 cell
  ui.tap(twill::kA);                   // add a 1/16 note at Q/4
  CHECK(ui.notes_at(Q / 4) == 1);
  const Tick fine = Q / 4 / 8;
  auto note = [&]() -> const twill::Note* {
    const twill::Note* found = nullptr;
    for (const twill::Note& x : ui.clip().notes)
      if (x.start >= Q / 4 && x.start < Q / 2) found = &x;
    return found;
  };
  // A + L + Left: an eighth of a step shorter.
  ui.step(twill::kA);
  ui.step(twill::kA | twill::kL);
  ui.step(twill::kA | twill::kL | twill::kLeft);
  ui.step(twill::kA | twill::kL);
  ui.step(twill::kL);
  ui.step(0);
  CHECK(note() && note()->length == Q / 4 - fine);
  // B + L + Right twice: starts two eighths later; the cursor stays on the grid and still finds it.
  ui.step(twill::kB);
  ui.step(twill::kB | twill::kL);
  ui.step(twill::kB | twill::kL | twill::kRight);
  ui.step(twill::kB | twill::kL);
  ui.step(twill::kB | twill::kL | twill::kRight);
  ui.step(twill::kB | twill::kL);
  ui.step(twill::kL);
  ui.step(0);
  CHECK(note() && note()->start == Q / 4 + 2 * fine);
  CHECK(ui.app.track() == 0);  // releasing L after a nudge doesn't switch tracks
  ui.tap(twill::kB);              // deletes it: the cursor's cell still finds the nudged note
  CHECK(!note());
}

void test_ui_roll_add_move_resize_delete_undo() {
  UiDriver ui;
  ui.tap(twill::kRight, twill::kSelect);  // to the piano roll (Kick track, cursor on its first note)
  CHECK(ui.app.view() == twill::App::View::PianoRoll);
  const size_t before = ui.clip().notes.size();
  const twill::Project original = ui.app.project();

  ui.tap(twill::kRight);  // one 1/16 step to an empty cell
  ui.tap(twill::kA);      // add
  CHECK(ui.clip().notes.size() == before + 1);
  CHECK(ui.notes_at(Q / 4) == 1);

  // A held + right: one step longer (one undo step for the whole hold).
  ui.step(twill::kA);
  ui.step(twill::kA | twill::kRight);
  ui.step(twill::kA);
  ui.step(0);
  const twill::Note* n = nullptr;
  for (const twill::Note& x : ui.clip().notes)
    if (x.start == Q / 4) n = &x;
  CHECK(n && n->length == Q / 2);

  // B held + right twice: moves two steps; B released after moving doesn't delete.
  ui.step(twill::kB);
  ui.step(twill::kB | twill::kRight);
  ui.step(twill::kB);
  ui.step(twill::kB | twill::kRight);
  ui.step(twill::kB);
  ui.step(0);
  CHECK(ui.notes_at(Q / 4) == 0);
  CHECK(ui.notes_at(3 * Q / 4) == 1);
  CHECK(ui.clip().notes.size() == before + 1);

  // B tap deletes it.
  ui.tap(twill::kB);
  CHECK(ui.clip().notes.size() == before);

  // Undo: delete, move (one step), resize, add.
  for (int i = 0; i < 4; ++i) ui.tap(twill::kB, twill::kSelect);
  // Same notes and tracks as before (note ids are never reused, so the next id stays advanced).
  bool same = ui.app.project().tracks == original.tracks;
  for (size_t i = 0; i < original.clips.size(); ++i)
    same = same && ui.app.project().clips[i].notes == original.clips[i].notes;
  CHECK(same);
  CHECK(!ui.app.history().can_undo());
}

void test_ui_rectangle_select_and_delete() {
  UiDriver ui;
  ui.tap(twill::kRight, twill::kSelect);
  const size_t before = ui.clip().notes.size();  // the Kick clip: beats 1-4 and an extra
  // Y held from the first note, across a whole beat and a half: selects the first two beats' notes.
  ui.step(twill::kY);
  for (int i = 0; i < 5; ++i) {
    ui.step(twill::kY | twill::kRight);
    ui.step(twill::kY);
  }
  ui.step(0);
  // Back to the first note and delete: the whole selection goes.
  for (int i = 0; i < 5; ++i) ui.tap(twill::kLeft);
  ui.tap(twill::kB);
  CHECK(ui.clip().notes.size() == before - 2);
}

void test_ui_arrangement_new_clip_and_undo() {
  UiDriver ui;
  CHECK(ui.app.view() == twill::App::View::Arrangement);
  ui.tap(twill::kDown);  // Snare, whose clip starts at bar 3: bar 1 is empty
  const size_t clips = ui.app.project().clips.size();
  const size_t placed = ui.app.project().tracks[1].arrangement.size();
  ui.tap(twill::kA);
  CHECK(ui.app.project().clips.size() == clips + 1);
  CHECK(ui.app.project().tracks[1].arrangement.size() == placed + 1);
  ui.tap(twill::kB, twill::kSelect);  // undo: one step removes both the clip and its placement
  CHECK(ui.app.project().clips.size() == clips);
  CHECK(ui.app.project().tracks[1].arrangement.size() == placed);
}

// In 7/8, the arrangement's bars are the song's: a new clip is a bar of 7/8, the cursor steps by
// them, and the menu's Time signature sets it.
void test_ui_time_signature() {
  UiDriver ui;
  ui.tap(twill::kMenu);
  int row = -1;
  const auto& fields = ui.app.inspector_fields();
  for (size_t i = 0; i < fields.size(); ++i)
    if (fields[i].label == "Time signature") row = int(i);
  CHECK(row >= 0);
  if (row < 0) return;
  CHECK(fields[size_t(row)].value() == "4/4");
  // Left/Right: every time signature in order; R: a top number at a time.
  auto adjust = [&](int step, bool coarse) { fields[size_t(row)].adjust(step, coarse); return fields[size_t(row)].value(); };
  CHECK(adjust(1, false) == "4/8");
  CHECK(adjust(1, false) == "4/16");
  CHECK(adjust(1, false) == "5/1");
  CHECK(adjust(-1, false) == "4/16");
  CHECK(adjust(-1, false) == "4/8");
  CHECK(adjust(-1, false) == "4/4");
  CHECK(adjust(1, true) == "5/4");
  CHECK(adjust(-1, true) == "4/4");
  for (int i = 0; i < 20; ++i) adjust(1, true);
  CHECK(adjust(0, false) == "16/4");  // as far as it goes
  for (int i = 0; i < 20; ++i) adjust(-1, true);
  CHECK(adjust(0, false) == "1/4");
  for (int i = 0; i < 10; ++i) adjust(-1, false);
  CHECK(adjust(0, false) == "1/1");
  for (int i = 0; i < 6; ++i) adjust(1, true);
  CHECK(adjust(0, false) == "7/1");
  adjust(1, false), adjust(1, false), adjust(1, false);
  CHECK_MSG(fields[size_t(row)].value() == "7/8", "%s", fields[size_t(row)].value().c_str());
  ui.tap(twill::kMenu);  // closed
  const Tick bar = 7 * Q / 2;
  CHECK(ui.app.project().bar_ticks() == bar);
  ui.tap(twill::kDown);  // Snare: bar 1 is empty
  ui.tap(twill::kA);
  const auto& arr = ui.app.project().tracks[1].arrangement;
  bool found = false;
  for (const twill::Placement& pl : arr)
    if (pl.start == 0) {
      found = true;
      CHECK(pl.length == bar);
      const twill::Clip* c = ui.app.project().find_clip(pl.clip_id);
      CHECK(c && c->length == bar);
    }
  CHECK(found);
  ui.tap(twill::kRight);
  CHECK(ui.app.arrangement().cursor_song_position() % bar == 0 && ui.app.arrangement().cursor_song_position() > 0);
}

// Left and Right step a clip at a time: on a four-bar clip the cursor goes straight past it, never
// part way along it where nothing shows it moving.
void test_ui_arrangement_steps_over_clips() {
  UiDriver ui;
  const uint32_t id = ui.app.project().tracks[0].arrangement.at(0).clip_id;
  const Tick bar = 4 * twill::kTicksPerQuarter;
  ui.app.history().set_arrangement(0, {twill::Placement{0, id, 0, 4 * bar}, twill::Placement{5 * bar, id, 0, 2 * bar}});
  auto at = [&](int want) {
    const int got = int(ui.app.arrangement().cursor_song_position() / bar);
    CHECK_MSG(got == want, "cursor at bar %d, wanted %d", got + 1, want + 1);
  };
  at(0);
  ui.tap(twill::kRight); at(4);  // past the four-bar clip, to the empty bar after it
  ui.tap(twill::kRight); at(5);  // the next clip
  ui.tap(twill::kRight); at(7);  // past it
  ui.tap(twill::kLeft);  at(5);  // back onto its start
  ui.tap(twill::kLeft);  at(4);
  ui.tap(twill::kLeft);  at(0);  // the long clip, at its start
  ui.tap(twill::kLeft);          // the track's header
  CHECK(ui.app.arrangement().cursor_song_position() == 0);
}

// Y held + d-pad selects the clips starting in a rectangle; Select + Y copies them, Select + R pastes
// independent copies at the cursor keeping their layout (replacing what's in the way, links among
// them kept) and leaves them selected; Y duplicates the selection, linked, after itself; B held +
// Right moves it; B deletes it; undo brings it back.
void test_ui_arrangement_selection() {
  using twill::Placement;
  UiDriver ui;
  const Tick bar = 4 * twill::kTicksPerQuarter;
  auto& tracks = ui.app.project().tracks;
  const uint32_t kick = tracks[0].arrangement.at(0).clip_id, snare = tracks[1].arrangement.at(0).clip_id;
  ui.app.history().set_arrangement(0, {Placement{0, kick, 0, bar}, Placement{bar, kick, 0, bar}});
  ui.app.history().set_arrangement(1, {Placement{0, snare, 0, 2 * bar}});
  auto starts = [&](int t) {
    std::vector<int> v;
    for (const Placement& pl : tracks[size_t(t)].arrangement) v.push_back(int(pl.start / bar));
    std::sort(v.begin(), v.end());
    return v;
  };
  auto at = [&](int t, int b) -> const Placement* {
    for (const Placement& pl : tracks[size_t(t)].arrangement)
      if (pl.start == b * bar) return &pl;
    return nullptr;
  };
  // Select: Y down on Kick bar 1, Right and Down, Y up: Kick bars 1 and 2, Snare bar 1.
  ui.step(twill::kY);
  ui.step(twill::kY | twill::kRight);
  ui.step(twill::kY);
  ui.step(twill::kY | twill::kDown);
  ui.step(twill::kY);
  ui.step(0);
  CHECK_MSG(ui.app.arrangement().selected_count() == 3, "%d selected", ui.app.arrangement().selected_count());
  CHECK(starts(0) == std::vector<int>({0, 1}));  // Y's release selected, it didn't duplicate
  ui.tap(twill::kY, twill::kSelect);
  CHECK_MSG(ui.app.message_text() == "Copied 3 clips", "%s", ui.app.message_text().c_str());

  // Paste on Kick at bar 3: Kick 3 and 4 (one new clip, placed twice), Snare 3-4.
  ui.tap(twill::kUp);  // Kick, bar 2: the cursor moving lets the selection go
  CHECK(ui.app.arrangement().selected_count() == 0);
  ui.tap(twill::kRight);  // past the bar-2 clip: bar 3
  ui.tap(twill::kR, twill::kSelect);
  CHECK(starts(0) == std::vector<int>({0, 1, 2, 3}));
  CHECK(starts(1) == std::vector<int>({0, 2}));
  const Placement *k3 = at(0, 2), *k4 = at(0, 3), *s3 = at(1, 2);
  CHECK(k3 && k4 && s3);
  if (!k3 || !k4 || !s3) return;
  CHECK(k3->clip_id == k4->clip_id && k3->clip_id != kick);  // independent of the original, linked to each other
  CHECK(s3->clip_id != snare && s3->length == 2 * bar);
  const twill::Clip* sc = ui.app.project().find_clip(s3->clip_id);
  CHECK(sc && sc->notes == ui.app.project().find_clip(snare)->notes);
  CHECK(ui.app.arrangement().selected_count() == 3);  // the pasted clips

  // Y: duplicated after themselves (bars 5-6), linked; the copies selected.
  const uint32_t pasted_kick = k3->clip_id, pasted_snare = s3->clip_id;
  ui.tap(twill::kY);
  CHECK(starts(0) == std::vector<int>({0, 1, 2, 3, 4, 5}));
  CHECK(starts(1) == std::vector<int>({0, 2, 4}));
  CHECK(at(0, 4) && at(0, 4)->clip_id == pasted_kick && at(1, 4) && at(1, 4)->clip_id == pasted_snare);
  CHECK(ui.app.arrangement().selected_count() == 3);

  // B held + Right: the copies a bar later.
  ui.step(twill::kB);
  ui.step(twill::kB | twill::kRight);
  ui.step(twill::kB);
  ui.step(0);
  CHECK(starts(0) == std::vector<int>({0, 1, 2, 3, 5, 6}));
  CHECK(starts(1) == std::vector<int>({0, 2, 5}));
  // B: gone; undo: back.
  ui.tap(twill::kB);
  CHECK(starts(0) == std::vector<int>({0, 1, 2, 3}));
  CHECK(starts(1) == std::vector<int>({0, 2}));
  ui.tap(twill::kB, twill::kSelect);
  CHECK(starts(0) == std::vector<int>({0, 1, 2, 3, 5, 6}));

  // Pasting over clips replaces them: on Hats at bar 1 (one clip, 8 bars long), with Bass below.
  auto to_bar_1 = [&] {
    for (int i = 0; i < 20 && ui.app.arrangement().cursor_bar() != 0; ++i)
      ui.tap(ui.app.arrangement().cursor_bar() < 0 ? twill::kRight : twill::kLeft);
  };
  ui.tap(twill::kDown);
  ui.tap(twill::kDown);  // Hats
  to_bar_1();
  ui.step(twill::kY);  // select Kick and Snare at bar 1 again, from Hats up
  ui.step(twill::kY | twill::kUp);
  ui.step(twill::kY);
  ui.step(twill::kY | twill::kUp);
  ui.step(twill::kY);
  ui.step(twill::kY | twill::kRight);
  ui.step(twill::kY);
  ui.step(0);
  // That took in Hats' 8-bar clip too (it starts at bar 1): 4 clips.
  CHECK_MSG(ui.app.arrangement().selected_count() == 4, "%d selected", ui.app.arrangement().selected_count());
  ui.tap(twill::kY, twill::kSelect);
  for (int i = 0; i < 3; ++i) ui.tap(twill::kDown);  // Bass, whose 8-bar clip is replaced
  CHECK(ui.app.track() == 3);
  to_bar_1();
  ui.tap(twill::kR, twill::kSelect);
  CHECK(starts(3) == std::vector<int>({0, 1}));  // Kick's two bars
  CHECK(starts(4) == std::vector<int>({0}) && tracks[4].arrangement[0].length == 2 * bar);  // Snare's, over Chords
  CHECK(starts(5).size() == 1 && tracks[5].arrangement[0].length == 8 * bar);  // Hats' long clip, over Lead
}

// Y duplicates when it's let go of, not when it goes down; a Y whose press went to Select + Y
// (copy) does nothing when let go of after Select.
void test_ui_arrangement_y_on_release() {
  UiDriver ui;
  const size_t placed = ui.app.project().tracks[0].arrangement.size();
  ui.step(twill::kY);
  CHECK(ui.app.project().tracks[0].arrangement.size() == placed);
  ui.step(0);
  CHECK(ui.app.project().tracks[0].arrangement.size() == placed + 1);
  ui.step(twill::kSelect);
  ui.step(twill::kSelect | twill::kY);  // copy
  ui.step(twill::kY);  // Select up first
  ui.step(0);
  CHECK(ui.app.project().tracks[0].arrangement.size() == placed + 1);
}

// Y held still for half a second selects the clip under the cursor instead of duplicating it, and
// Select + Y then copies just that clip.
void test_ui_arrangement_y_hold_selects() {
  UiDriver ui;
  const size_t placed = ui.app.project().tracks[0].arrangement.size();
  for (int i = 0; i < 20; ++i) ui.step(twill::kY);  // 320 ms: not yet
  CHECK(ui.app.arrangement().selected_count() == 0);
  for (int i = 0; i < 20; ++i) ui.step(twill::kY);  // 640 ms
  CHECK_MSG(ui.app.arrangement().selected_count() == 1, "%d selected", ui.app.arrangement().selected_count());
  ui.step(0);
  CHECK(ui.app.project().tracks[0].arrangement.size() == placed);  // no duplicate
  CHECK(ui.app.arrangement().selected_count() == 1);
  // A quick tap still duplicates (the selection, now).
  ui.tap(twill::kY);
  CHECK(ui.app.project().tracks[0].arrangement.size() == placed + 1);
}

// Undo after deleting a clip, letting go of Select before B: the clip comes back and stays. (B's
// release used to reach the arrangement as a plain B, which deletes on release.)
void test_ui_undo_delete_select_first() {
  UiDriver ui;
  const size_t placed = ui.app.project().tracks[0].arrangement.size();
  CHECK(placed > 0 && ui.app.project().tracks[0].arrangement[0].start == 0);  // the cursor's on it
  ui.tap(twill::kB);  // delete
  CHECK(ui.app.project().tracks[0].arrangement.size() == placed - 1);
  ui.step(twill::kSelect);
  ui.step(twill::kSelect | twill::kB);  // undo
  ui.step(twill::kB);                   // Select up first
  ui.step(0);
  CHECK_MSG(ui.app.project().tracks[0].arrangement.size() == placed, "%zu clips, wanted %zu",
            ui.app.project().tracks[0].arrangement.size(), placed);
  // And the other way round, B up first.
  ui.tap(twill::kB);
  ui.step(twill::kSelect);
  ui.step(twill::kSelect | twill::kB);
  ui.step(twill::kSelect);
  ui.step(0);
  CHECK(ui.app.project().tracks[0].arrangement.size() == placed);
}

// The app loads a preset with its samples in the background, keeps them while a track uses it, and
// refuses one that needs more memory than the platform allows.
void test_app_multisample() {
  UiDriver ui;
  ui.audio = true;
  const std::string xml = R"(<DecentSampler><groups release="0.5">
    <group><sample path="s/low.wav" rootNote="48" loNote="0" hiNote="59"/>
           <sample path="s/high.wav" rootNote="72" loNote="60" hiNote="127"/>
           <sample path="s/gone.wav" rootNote="100" loNote="100" hiNote="100"/></group>
  </groups></DecentSampler>)";
  ui.platform.write_file("lib/Test.dspreset", std::vector<uint8_t>(xml.begin(), xml.end()));
  ui.platform.write_file("lib/s/low.wav", sine_wav(48000, 1));
  ui.platform.write_file("lib/s/high.wav", sine_wav(48000, 2));
  std::string err;
  // Not there at once: it's on its way. (The web build has no threads: it loads at once.)
#ifndef __EMSCRIPTEN__
  CHECK(!ui.app.load_multisample("lib/Test.dspreset", &err) && err.empty());
  CHECK(ui.app.multisample_loading("lib/Test.dspreset"));
#else
  ui.app.load_multisample("lib/Test.dspreset", &err);
#endif
  ui.app.finish_loading();
  CHECK(!ui.app.multisample_loading("lib/Test.dspreset"));
  const twill::Multisample* m = ui.app.load_multisample("lib/Test.dspreset", &err);
  CHECK_MSG(m && m->zones.size() == 3 && m->name == "Test", "%s", err.c_str());
  CHECK(ui.app.multisample_missing("lib/Test.dspreset") == 1);
  CHECK(m && m->zones[0].sample == "lib/s/low.wav");
  CHECK(ui.app.multisample_bytes("lib/Test.dspreset") == 48000 * 2 + 48000 * 2 * 2);  // 16-bit: mono, then stereo
  // On a track, it plays; its samples stay loaded while it's used, though no track names them.
  twill::Track t = ui.app.project().tracks[0];
  t.instrument = twill::InstrumentType::Sampler;
  t.sampler.mode = twill::SamplerMode::Multi;
  t.sampler.preset = "lib/Test.dspreset";
  ui.app.history().change_track(0, t);
  ui.step(0);
  ui.app.engine().live_note(0, 50, 100);
  for (int i = 0; i < 5; ++i) ui.step(0);
  CHECK(ui.app.engine().active_voices() == 1);
  ui.app.engine().live_note(0, 50, 0);
  for (int i = 0; i < 120; ++i) ui.step(0);  // two seconds: the unused check runs
  CHECK(ui.app.loaded_samples() >= 2);
  CHECK(ui.app.load_multisample("lib/Test.dspreset") == m);
  // Past the budget: not loaded, and said.
  ui.platform.budget = 1000;
  std::string big = xml;  // samples of its own: shared ones cost nothing more
  for (size_t at; (at = big.find("\"s/")) != std::string::npos;) big.replace(at, 3, "\"s2/");
  ui.platform.write_file("lib/Big.dspreset", std::vector<uint8_t>(big.begin(), big.end()));
  ui.platform.write_file("lib/s2/low.wav", sine_wav(48000, 1));
  const size_t before = ui.app.loaded_samples();
  ui.app.load_multisample("lib/Big.dspreset", &err);
  ui.app.finish_loading();
  CHECK_MSG(!ui.app.load_multisample("lib/Big.dspreset", &err) && err.find("Too big") == 0, "%s", err.c_str());
  CHECK(ui.app.loaded_samples() == before);
  ui.app.load_multisample("lib/Nothing.dspreset", &err);
  ui.app.finish_loading();
  CHECK(!ui.app.load_multisample("lib/Nothing.dspreset", &err) && !err.empty());
  // A preset that loads while the song plays reaches the engine without an edit.
  ui.platform.budget = 0;
  t.sampler.preset = "lib/Other.dspreset";
  ui.platform.write_file("lib/Other.dspreset", std::vector<uint8_t>(xml.begin(), xml.end()));
  ui.app.history().change_track(0, t);
  CHECK(ui.wait_for_loads());
  ui.app.engine().live_note(0, 50, 100);
  for (int i = 0; i < 5; ++i) ui.step(0);
  CHECK_MSG(ui.app.engine().active_voices() == 1, "%d voices", ui.app.engine().active_voices());
  ui.app.engine().live_note(0, 50, 0);
  // The one no track uses any more is let go.
  for (int i = 0; i < 120; ++i) ui.step(0);
  CHECK(!ui.app.multisample_loading("lib/Test.dspreset"));
  ui.app.load_multisample("lib/Test.dspreset");
#ifndef __EMSCRIPTEN__
  CHECK(ui.app.multisample_loading("lib/Test.dspreset"));  // loading again
#endif
  ui.app.finish_loading();
}

// Picking a preset in the sound view: Multi mode, the browser showing presets, the preset loading,
// then its amp envelope becoming the track's.
void test_ui_pick_multisample() {
  UiDriver ui;
  const std::string xml = R"(<DecentSampler><groups attack="0.02" release="0.5">
    <group><sample path="s/c4.wav" rootNote="60"/></group></groups></DecentSampler>)";
  ui.platform.write_file("samples/Piano/Piano.dspreset", std::vector<uint8_t>(xml.begin(), xml.end()));
  ui.platform.write_file("samples/Piano/s/c4.wav", sine_wav(48000, 1));
  ui.tap(twill::kLeft, twill::kSelect);  // arrangement -> mixer
  ui.tap(twill::kLeft, twill::kSelect);  // -> sound view
  for (int i = 0; i < 6; ++i) ui.tap(twill::kRight);  // engine -> Sampler, Slicer, Drum kit, Multisampler
  CHECK(ui.app.project().tracks[0].sampler.mode == twill::SamplerMode::Multi);
  CHECK(std::string(twill::App::sound_name(ui.app.project().tracks[0])) == "Multisampler");
  ui.tap(twill::kDown, 0, 4);  // past Load, Save and Polyphony: Library preset
  ui.tap(twill::kA);     // the browser, in samples/: [Up a folder], Factory/ (selected), Piano/
  ui.tap(twill::kDown);
  ui.tap(twill::kA);     // into Piano/: [Up a folder], s/ (selected), Piano.dspreset; no WAVs listed
  ui.tap(twill::kDown);
  ui.tap(twill::kA);     // pick it
  CHECK(ui.wait_for_loads());
  const twill::Track& t = ui.app.project().tracks[0];
  CHECK_MSG(t.sampler.preset == "samples/Piano/Piano.dspreset", "preset \"%s\"", t.sampler.preset.c_str());
  CHECK_MSG(std::fabs(twill::env_seconds(t.tone.release) - 0.5f) < 0.01f, "release %.3f s", twill::env_seconds(t.tone.release));
  CHECK(std::fabs(twill::env_seconds(t.tone.attack) - 0.02f) < 0.001f);
  // Everything in it plays: no notice, unless the track plays one note at a time.
  CHECK(ui.app.notice_open() == (t.voices <= 1));
  ui.tap(twill::kA);
  ui.tap(twill::kB, twill::kSelect);  // one undo takes the preset and its envelope back
  CHECK(ui.app.project().tracks[0].sampler.preset.empty());
  {
    twill::Track one = ui.app.project().tracks[0];
    one.voices = 1;
    ui.app.history().change_track(0, one);
    ui.app.pick_multisample(0, "samples/Piano/Piano.dspreset");
    CHECK(ui.wait_for_loads());
    CHECK(ui.app.notice_open() && ui.app.notice_text().find("raise Polyphony") != std::string::npos);
    ui.tap(twill::kA);
    one = ui.app.project().tracks[0];
    one.voices = 8;
    ui.app.history().change_track(0, one);
    ui.app.pick_multisample(0, "samples/Piano/Piano.dspreset");
    CHECK(ui.wait_for_loads());
    CHECK(!ui.app.notice_open());
    CHECK(ui.app.project().tracks[0].voices == 8);  // the voices are the user's to set
  }

  // One with things the app doesn't play: a notice says what, until A.
  const std::string fx = R"(<DecentSampler><effects><effect type="reverb"/></effects>
    <groups><group><sample path="s/c4.wav" rootNote="60" trigger="release"/><sample path="s/c4.wav" rootNote="60"/></group></groups></DecentSampler>)";
  ui.platform.write_file("samples/Piano/Wet.dspreset", std::vector<uint8_t>(fx.begin(), fx.end()));
  ui.app.pick_multisample(0, "samples/Piano/Wet.dspreset");
  CHECK(ui.wait_for_loads());
  CHECK(ui.app.project().tracks[0].sampler.preset == "samples/Piano/Wet.dspreset");
  CHECK(ui.app.notice_open());
  const std::string text = ui.app.notice_text();
  CHECK(text.find("raise Voices") == std::string::npos);  // eight voices: no reminder
  CHECK_MSG(text.find("effects") != std::string::npos && text.find("release triggers") != std::string::npos, "%s", text.c_str());
  const uint64_t before = ui.app.history().revision();
  ui.tap(twill::kRight);  // the notice holds the buttons: nothing changes
  CHECK(ui.app.history().revision() == before);
  ui.tap(twill::kA);
  CHECK(!ui.app.notice_open());
  // A preset that can't load leaves the track as it was.
  ui.app.pick_multisample(0, "samples/Piano/None.dspreset");
  CHECK(ui.wait_for_loads());
  CHECK(ui.app.project().tracks[0].sampler.preset == "samples/Piano/Wet.dspreset");
}

// An SFZ file: headers and what they pass down, defines and includes, note names, and the opcodes
// as the format's documentation describes them.
void test_sfz_reader() {
  const std::string sfz = R"(// a comment
<control> default_path=Samples\Piano/ note_offset=0
#define $LOUD 64
<global> volume=-6 ampeg_release=0.8 /* a block
comment */ fil_type=lpf_2p cutoff=2000
#include "env.sfzh"
<group> lovel=1 hivel=$LOUD amp_veltrack=50
<region> sample=Soft C4.wav lokey=c4 hikey=e4 pitch_keycenter=c4 tune=-25 pan=-50
<region> sample=Soft F#4.flac key=f#4 transpose=1 loop_mode=loop_continuous loop_start=10 loop_end=999 loop_crossfade=0.02
<group> lovel=65 seq_length=2
<region> sample=hit1.wav key=36 seq_position=1 loop_mode=one_shot pitch_keytrack=0
<region> sample=hit2.wav key=36 seq_position=2 trigger=release
<group> lorand=0 hirand=0.5
<region> sample=r1.wav key=48
<group> lorand=0.5 hirand=1
<region> sample=r2.wav key=48 locc64=64
<region> sample=r3.wav key=48 hicc64=63
<region> sample=*sine key=50
<curve> v000=0
)";
  const std::string env = "<master> ampeg_attack=0.005 ampeg_sustain=50\n";
  twill::Multisample m;
  std::string err;
  auto includes = [&](const std::string& path, std::string& text) {
    if (path != "lib/env.sfzh") return false;
    text = env;
    return true;
  };
  CHECK_MSG(twill::read_multisample("lib/Piano.sfz", sfz, m, err, includes), "%s", err.c_str());
  CHECK_MSG(m.zones.size() == 5, "%zu zones", m.zones.size());
  CHECK(m.name == "Piano");
  if (m.zones.size() == 5) {
    const twill::Zone& a = m.zones[0];
    CHECK_MSG(a.sample == "lib/Samples/Piano/Soft C4.wav", "%s", a.sample.c_str());  // spaces kept, backslash a folder
    CHECK(a.lo_key == 60 && a.hi_key == 64 && a.root == 60 && a.lo_vel == 0 && a.hi_vel == 64);
    CHECK(std::fabs(a.tune - -0.25f) < 1e-5f && a.tune_after_keytrack);
    CHECK(std::fabs(a.gain - std::pow(10.0f, -6 / 20.0f)) < 1e-4f && std::fabs(a.pan - -0.5f) < 1e-5f);
    CHECK(std::fabs(a.veltrack - 0.5f) < 1e-5f && a.loop_if_marked && !a.loop);
    const twill::Zone& b = m.zones[1];
    CHECK(b.lo_key == 66 && b.hi_key == 66 && b.root == 66 && std::fabs(b.tune - 1) < 1e-5f);  // transpose: pitch only
    CHECK(b.loop && !b.loop_if_marked && b.loop_start == 10 && b.loop_end == 999 && b.loop_crossfade_s == 0.02f);
    const twill::Zone& h = m.zones[2];
    CHECK(h.one_shot && h.keytrack == 0 && h.seq == twill::SeqMode::RoundRobin && h.seq_length == 2 && h.lo_vel == 65);
    CHECK(h.veltrack == 1);  // the earlier group's veltrack ended with it
    // Random ranges, and the controller range played as if the pedal were up.
    CHECK(m.zones[3].sample == "lib/Samples/Piano/r1.wav" && m.zones[3].hi_rand == 0.5f);
    CHECK(m.zones[4].sample == "lib/Samples/Piano/r3.wav" && m.zones[4].lo_rand == 0.5f);
  }
  CHECK(m.has_envelope && std::fabs(m.envelope.attack - 0.005f) < 1e-6f && std::fabs(m.envelope.sustain - 0.5f) < 1e-6f &&
        std::fabs(m.envelope.release - 0.8f) < 1e-6f);
  std::string unused;
  for (const std::string& u : m.unused) unused += u + ", ";
  for (const char* want : {"filters", "release triggers", "built-in waveforms", "velocity curves", "controller ranges"})
    CHECK_MSG(unused.find(want) != std::string::npos, "unused: %s (no %s)", unused.c_str(), want);
  // Key switches: only the default articulation plays.
  const std::string ks = "<control> sw_default=c1\n<group> sw_last=c1\n<region> sample=a.wav\n<group> sw_last=d1\n<region> sample=b.wav\n";
  CHECK(twill::read_multisample("k.sfz", ks, m, err) && m.zones.size() == 1 && m.zones[0].sample == "a.wav");
  CHECK(!twill::read_multisample("e.sfz", "<control> default_path=x/\n", m, err) && !err.empty());
  CHECK(twill::is_multisample_file("A.SFZ") && twill::is_multisample_file("b.dspreset") && !twill::is_multisample_file("c.wav"));
}

// SFZ playing: a one-shot plays past its note's end, key tracking off keeps the pitch, velocity
// tracking off keeps the level, and random ranges pick one zone a note.
void test_sfz_playing() {
  std::map<std::string, std::shared_ptr<twill::SampleData>> samples;
  auto level_sample = [&](const std::string& name, float level, int frames) {
    auto d = std::make_shared<twill::SampleData>();
    d->source_rate = 48000;
    d->set_from_float(std::vector<float>(size_t(frames), level), 1);
    samples[name] = d;
  };
  level_sample("long.wav", 0.2f, 48000);
  level_sample("lo.wav", 0.1f, 48000);
  level_sample("hi.wav", 0.3f, 48000);
  std::string err;
  twill::Multisample m;
  CHECK(twill::read_sfz("<region> sample=long.wav key=36 loop_mode=one_shot pitch_keytrack=0 amp_veltrack=0\n"
                        "<region> sample=lo.wav key=48 lorand=0 hirand=0.5\n<region> sample=hi.wav key=48 lorand=0.5\n",
                        "", m, err));
  twill::Project p = make_project();
  p.tracks[0].instrument = twill::InstrumentType::Sampler;
  p.tracks[0].sampler.mode = twill::SamplerMode::Multi;
  p.tracks[0].sampler.preset = "x.sfz";
  p.tracks[0].voices = 8;
  p.tracks[0].tone.attack = 0;
  p.tracks[0].tone.sustain = 1;
  p.tracks[0].tone.release = 0;
  p.tracks[0].level = 0.5f;
  twill::Engine e(16);
  e.submit(twill::build_snapshot(p, 16, 1, [&](const std::string& path) { return samples.count(path) ? samples[path].get() : nullptr; },
                                 [&](const std::string&) { return &m; }));
  std::vector<float> buf(2 * 4800);
  e.live_note(0, 36, 30);  // soft, but velocity doesn't matter here
  e.render(buf.data(), 4800);
  const float held = std::fabs(buf[2 * 4000]);
  e.live_note(0, 36, 0);
  e.render(buf.data(), 4800);
  CHECK_MSG(held > 0 && std::fabs(std::fabs(buf[2 * 4000]) - held) < 1e-4f, "one-shot %.3f then %.3f", held, std::fabs(buf[2 * 4000]));
  for (int i = 0; i < 12; ++i) e.render(buf.data(), 4800);
  std::set<int> heard;
  for (int i = 0; i < 40; ++i) {
    e.live_note(0, 48, 127);
    e.render(buf.data(), 4800);
    CHECK(e.active_voices() == 1);
    heard.insert(int(std::lround(std::fabs(buf[2 * 4000]) * 1000)));
    e.live_note(0, 48, 0);
    e.render(buf.data(), 4800);
  }
  CHECK_MSG(heard.size() == 2, "%zu levels", heard.size());
}

void test_sfz_unreadable_tuning_stays_in_the_sample() {
  twill::SampleData sample;
  sample.source_rate = 48000;
  sample.set_from_float(std::vector<float>(4800, 0.2f), 1);
  std::string err;
  twill::Multisample m;
  CHECK(twill::read_sfz("<region> sample=a.wav key=48 tune=nan offset=100\n", "", m, err));
  twill::Project p = make_project();
  p.tracks[0].instrument = twill::InstrumentType::Sampler;
  p.tracks[0].sampler.mode = twill::SamplerMode::Multi;
  p.tracks[0].sampler.preset = "x.sfz";
  twill::Engine e(16);
  e.submit(twill::build_snapshot(p, 16, 1, [&](const std::string&) { return &sample; },
                                 [&](const std::string&) { return &m; }));
  std::vector<float> buf(2 * 480);
  e.live_note(0, 48, 100);
  e.render(buf.data(), 480);
  CHECK(e.active_voices() == 1);
}

void test_ui_track_settings_engine_to_sampler() {
  UiDriver ui;
  ui.tap(twill::kLeft);  // Kick's header
  ui.tap(twill::kX);     // its settings, on Engine
  for (int i = 0; i < 3; ++i) ui.tap(twill::kRight);  // bass drum -> snare -> hi-hat -> sampler
  CHECK(ui.app.project().tracks[0].instrument == twill::InstrumentType::Sampler);
  CHECK(std::string(twill::App::sound_name(ui.app.project().tracks[0])) == "Sampler");
  CHECK(ui.app.inspector_open());
  ui.tap(twill::kDown);  // "Sound settings"
  ui.tap(twill::kA);     // goes to the Sound view, where the sample is chosen
  CHECK(!ui.app.inspector_open());
  CHECK(ui.app.view() == twill::App::View::Instrument);
  ui.tap(twill::kB, twill::kSelect);  // undo: a synth again
  CHECK(ui.app.project().tracks[0].instrument == twill::InstrumentType::Macro);
}

void test_ui_browser_up_a_folder() {
  UiDriver ui;
  ui.tap(twill::kLeft, twill::kSelect);  // arrangement -> mixer
  ui.tap(twill::kLeft, twill::kSelect);  // -> sound view
  for (int i = 0; i < 3; ++i) ui.tap(twill::kRight);  // engine -> sampler
  ui.tap(twill::kDown, 0, 4);  // past Load, Save and Polyphony: Sample
  ui.tap(twill::kA);     // the browser, in samples/: [Up a folder], Factory/ (selected)
  ui.tap(twill::kA);     // into Factory/: [Up a folder], 36 Kick.wav (selected), ...
  ui.tap(twill::kUp);    // "Up a folder"
  ui.tap(twill::kA);     // back in samples/, Factory/ selected
  ui.tap(twill::kA);     // into Factory/ again
  ui.tap(twill::kA);     // pick 36 Kick
  CHECK(ui.app.project().tracks[0].sampler.sample == "samples/Factory/36 Kick.wav");
}

// A loop crossfade: a sample that rises steadily, looped from a tenth of the way to the end, jumps
// at each turn of a plain loop; crossfaded (either curve), its steps stay small.
void test_multisample_loop_crossfade() {
  auto d = std::make_shared<twill::SampleData>();
  d->source_rate = 48000;
  std::vector<float> ramp(4800);
  for (size_t i = 0; i < ramp.size(); ++i) ramp[i] = 0.8f * float(i) / float(ramp.size());
  d->set_from_float(ramp, 1);
  auto biggest_step = [&](int xfade, bool linear) {
    twill::Multisample m;
    twill::Zone z;
    z.sample = "ramp.wav";
    z.root = 60;
    z.loop = true;
    z.loop_start = 1000;
    z.loop_end = 4499;
    z.loop_crossfade = xfade;
    z.crossfade_linear = linear;
    m.zones.push_back(z);
    twill::Project p = make_project();
    p.tracks[0].instrument = twill::InstrumentType::Sampler;
    p.tracks[0].sampler.mode = twill::SamplerMode::Multi;
    p.tracks[0].sampler.preset = "x.dspreset";
    p.tracks[0].tone.attack = 0;
    p.tracks[0].tone.sustain = 1;
    p.tracks[0].send_reverb = p.tracks[0].send_delay = p.tracks[0].send_chorus = 0;
    twill::Engine e(8);
    e.submit(twill::build_snapshot(p, 16, 1, [&](const std::string&) { return d.get(); },
                                   [&](const std::string&) { return &m; }));
    std::vector<float> buf(2 * 24000);
    e.live_note(0, 60, 127);
    e.render(buf.data(), 24000);
    float most = 0;
    for (int i = 6000; i < 24000; ++i) most = std::max(most, std::fabs(buf[size_t(2 * i)] - buf[size_t(2 * i - 2)]));
    return most;
  };
  const float plain = biggest_step(0, false), equal = biggest_step(800, false), linear = biggest_step(800, true);
  CHECK_MSG(plain > 0.1f, "plain loop's jump %.4f", plain);
  CHECK_MSG(equal < plain / 10 && linear < plain / 10, "steps: plain %.4f, equal power %.4f, linear %.4f", plain, equal, linear);
}

// The preset browser and DecentSampler library bundles: one with a single preset is listed as that
// preset, by the bundle's name; one with several opens to just its presets.
void test_ui_browser_bundles() {
  UiDriver ui;
  const std::string xml = R"(<DecentSampler><groups><group><sample path="Samples/c4.wav" rootNote="60"/></group></groups></DecentSampler>)";
  for (const char* f : {"samples/Libs/Piano.dsbundle/Piano.dspreset", "samples/Libs/Museum.dsbundle/A Lead.dspreset",
                        "samples/Libs/Museum.dsbundle/B Bass.dspreset"})
    ui.platform.write_file(f, std::vector<uint8_t>(xml.begin(), xml.end()));
  for (const char* f : {"samples/Libs/Piano.dsbundle/Samples/c4.wav", "samples/Libs/Museum.dsbundle/Samples/c4.wav"})
    ui.platform.write_file(f, sine_wav(48000, 1, 0.1f));
  ui.platform.write_file("samples/Libs/Museum.dsbundle/Images/bg.png", {1, 2, 3});
  ui.tap(twill::kLeft, twill::kSelect);
  ui.tap(twill::kLeft, twill::kSelect);  // sound view
  for (int i = 0; i < 6; ++i) ui.tap(twill::kRight);  // Multisampler
  ui.tap(twill::kDown, 0, 4);  // past Load, Save and Polyphony: Library preset
  ui.tap(twill::kA);     // samples/: [Up a folder], Factory/ (selected), Libs/
  ui.tap(twill::kDown);
  ui.tap(twill::kA);     // Libs/: [Up a folder], Museum (selected; a folder of presets), Piano (its preset)
  ui.tap(twill::kDown);
  ui.tap(twill::kA);     // Piano: picked, no folder to go into
  CHECK(ui.wait_for_loads());
  CHECK_MSG(ui.app.project().tracks[0].sampler.preset == "samples/Libs/Piano.dsbundle/Piano.dspreset", "%s",
            ui.app.project().tracks[0].sampler.preset.c_str());
  if (ui.app.notice_open()) ui.tap(twill::kA);
  ui.tap(twill::kA);     // the browser again: in Libs/, on Piano
  ui.tap(twill::kUp);    // Museum
  ui.tap(twill::kA);     // inside: [Up a folder], A Lead (selected), B Bass; no Samples/ or Images/
  ui.tap(twill::kLeft);  // the top, [Up a folder]
  ui.tap(twill::kDown);  // the first entry: A Lead (were the folders listed, Images/ would come first)
  ui.tap(twill::kA);
  CHECK(ui.wait_for_loads());
  CHECK_MSG(ui.app.project().tracks[0].sampler.preset == "samples/Libs/Museum.dsbundle/A Lead.dspreset", "%s",
            ui.app.project().tracks[0].sampler.preset.c_str());
}

// The browser: Left to the top of the list, Right to the end, R + Up/Down ten at a time.
void test_ui_browser_jumps() {
  UiDriver ui;
  for (int i = 0; i < 25; ++i) {
    char name[64];
    std::snprintf(name, sizeof name, "samples/Many/f%02d.wav", i);
    ui.platform.write_file(name, sine_wav(48000, 1, 0.05f));
  }
  ui.tap(twill::kLeft, twill::kSelect);
  ui.tap(twill::kLeft, twill::kSelect);  // sound view
  for (int i = 0; i < 3; ++i) ui.tap(twill::kRight);  // Sampler
  ui.tap(twill::kDown, 0, 4);  // past Load, Save and Polyphony: Sample
  ui.tap(twill::kA);     // samples/: [Up a folder], Factory/ (selected), Many/
  ui.tap(twill::kDown);
  ui.tap(twill::kA);     // Many/: [Up a folder], f00 (selected) ... f24
  ui.tap(twill::kRight);  // the end
  ui.tap(twill::kA);
  CHECK(ui.app.project().tracks[0].sampler.sample == "samples/Many/f24.wav");
  ui.tap(twill::kA);      // the browser again, on f24
  ui.tap(twill::kLeft);   // the top: [Up a folder]
  ui.tap(twill::kDown, twill::kR);  // ten on: f09
  ui.tap(twill::kDown, twill::kR);  // f19
  ui.tap(twill::kDown, twill::kR);  // stops at the end: f24
  ui.tap(twill::kUp, twill::kR);    // f14
  ui.tap(twill::kA);
  CHECK_MSG(ui.app.project().tracks[0].sampler.sample == "samples/Many/f14.wav", "%s",
            ui.app.project().tracks[0].sampler.sample.c_str());
}

void test_ui_sound_view_kit() {
  UiDriver ui;
  CHECK(ui.platform.files.count("samples/Factory/36 Kick.wav") == 1);  // factory sounds were made
  {
    // An older version's file is replaced on the next start; an unchanged one is left alone.
    twill::NullPlatform pl;
    pl.write_file("samples/Factory/46 Open Hat.wav", std::vector<uint8_t>{1, 2, 3});
    CHECK(twill::make_factory_sounds(pl) > 1);
    CHECK(pl.files["samples/Factory/46 Open Hat.wav"].size() > 3);
    CHECK(twill::make_factory_sounds(pl) == 0);
  }
  ui.tap(twill::kLeft, twill::kSelect);  // arrangement -> mixer
  ui.tap(twill::kLeft, twill::kSelect);  // -> sound view
  CHECK(ui.app.view() == twill::App::View::Instrument);
  // Engine: bass drum -> snare -> hi-hat -> Sampler -> Slicer -> Drum kit, which, with no drums yet,
  // starts as the factory kit.
  for (int i = 0; i < 5; ++i) ui.tap(twill::kRight);
  CHECK(std::string(twill::App::sound_name(ui.app.project().tracks[0])) == "Drum kit");
  CHECK(ui.app.project().tracks[0].sampler.kit[0].sample == "samples/Factory/36 Kick.wav");
  ui.tap(twill::kDown);  // Load a kit
  ui.tap(twill::kA);      // the list: the factory kit first
  CHECK(ui.app.inspector_open() && ui.app.inspector_fields().size() == 1);
  ui.tap(twill::kA);      // load it
  const twill::Track& t = ui.app.project().tracks[0];
  CHECK(t.instrument == twill::InstrumentType::Sampler);
  CHECK(t.sampler.mode == twill::SamplerMode::Kit);
  CHECK(t.sampler.kit[0].sample == "samples/Factory/36 Kick.wav");
  CHECK(ui.app.load_sample(t.sampler.kit[0].sample) != nullptr);
  // With the kit's settings: General MIDI notes, hats in a choke group, the open hat decayed.
  CHECK(t.sampler.kit[38 - twill::kKitFirstNote].sample == "samples/Factory/38 Snare.wav");
  CHECK(t.sampler.kit[42 - twill::kKitFirstNote].choke == 1 && t.sampler.kit[46 - twill::kKitFirstNote].choke == 1);
  CHECK(t.sampler.kit[46 - twill::kKitFirstNote].decay < 1 && t.sampler.kit[51 - twill::kKitFirstNote].decay == 1);
  // Loading is one edit: undo brings back the kit before it (the factory kit Drum kit started with),
  // and once more the Slicer with no pads; the list stays open to try another.
  CHECK(ui.app.inspector_open());
  ui.tap(twill::kB);  // close the list
  ui.tap(twill::kB, twill::kSelect);
  CHECK(ui.app.project().tracks[0].sampler.mode == twill::SamplerMode::Kit);
  CHECK(ui.app.project().tracks[0].sampler.kit[0].sample == "samples/Factory/36 Kick.wav");
  ui.tap(twill::kB, twill::kSelect);
  CHECK(ui.app.project().tracks[0].sampler.mode == twill::SamplerMode::Slice);
  CHECK(ui.app.project().tracks[0].sampler.kit[0].sample.empty());
  for (int i = 0; i < 4; ++i) ui.tap(twill::kB, twill::kSelect);  // undo the other engine changes
  CHECK(ui.app.project().tracks[0].instrument == twill::InstrumentType::Macro);
}

// Sound presets: a file keeps a track's whole sound and nothing of its mix; loading puts back
// exactly that.
void test_sound_preset_file() {
  twill::Project p = rich_project();
  twill::Track src = p.tracks[1];  // a kit, with a filter
  src.voices = 0;                  // legato
  src.mods[2] = twill::Modulator{twill::ModType::Envelope, twill::kParamCutoff, 0.6f, twill::LfoShape::Sine, 0.5f, false, 0.1f, 0.3f, true};
  src.level = 0.33f;
  src.pan = 0.5f;
  src.send_delay = 0.7f;
  src.timing_ms = -42;  // part of the sound
  src.swing = 70;       // not: the music's
  const std::vector<uint8_t> bytes = twill::save_sound(src, "Crunchy Kit");
  twill::Track got;
  std::string err;
  CHECK(twill::load_sound(bytes.data(), bytes.size(), got, err));
  CHECK(got.name == "Crunchy Kit");
  twill::Track want;
  twill::copy_sound(src, want);
  want.name = "Crunchy Kit";
  CHECK(got == want);  // the sound, and none of the mix (level, pan, sends at their defaults)
  // Onto another track: its mix and name stay.
  twill::Track dest = p.tracks[0];
  twill::copy_sound(got, dest);
  CHECK(dest.level == p.tracks[0].level && dest.pan == p.tracks[0].pan && dest.name == p.tracks[0].name);
  CHECK(dest.sampler == src.sampler && dest.tone == src.tone && dest.voices == 0 && dest.mods[2] == src.mods[2]);
  CHECK(dest.timing_ms == -42);
  CHECK(dest.swing == p.tracks[0].swing);
  // Not a sound: refused with a reason.
  std::vector<uint8_t> junk = {1, 2, 3};
  CHECK(!twill::load_sound(junk.data(), junk.size(), got, err) && !err.empty());
}

// Saving a sound from the sound view and loading it back, with the buttons.
void test_ui_sound_presets() {
  UiDriver ui;
  ui.tap(twill::kLeft, twill::kSelect);
  ui.tap(twill::kLeft, twill::kSelect);  // sound view
  ui.app.set_track(1);                   // a synth track
  ui.step(0);
  twill::Track t = ui.app.project().tracks[1];
  t.macro.engine = 3;
  t.macro.timbre = 0.2f;
  t.tone.filter = twill::FilterType::LowHighPass;
  t.tone.hp_cutoff = 0.4f;
  t.voices = 0;
  ui.app.history().change_track(1, t);
  const twill::Track saved = ui.app.project().tracks[1];
  ui.tap(twill::kDown, 0, 2);  // Save the sound
  ui.tap(twill::kA);           // the name editor, with the track's name
  ui.tap(twill::kA);           // save
  const std::string path = std::string("sounds/") + saved.name + ".twillsound";
  CHECK_MSG(ui.platform.files.count(path) == 1, "no %s", path.c_str());
  // Change the sound and the mix, then load the preset: the sound comes back, the mix stays.
  t = ui.app.project().tracks[1];
  t.macro.engine = 7;
  t.tone.filter = twill::FilterType::Off;
  t.level = 0.25f;
  ui.app.history().change_track(1, t);
  ui.tap(twill::kUp);  // Load a sound preset
  ui.tap(twill::kA);   // the list
  CHECK(ui.app.inspector_open());
  CHECK(ui.app.inspector_fields().size() == 1 && ui.app.inspector_fields()[0].label == saved.name);
  ui.tap(twill::kA);   // load it
  const twill::Track& now = ui.app.project().tracks[1];
  CHECK(now.macro == saved.macro && now.tone == saved.tone && now.voices == 0);
  CHECK(now.level == 0.25f);
  CHECK(now.name == saved.name);
  ui.tap(twill::kB);                  // close the list
  ui.tap(twill::kB, twill::kSelect);  // undo the load
  CHECK(ui.app.project().tracks[1].macro.engine == 7);
  // Saving over it with a different sound asks first; the first A leaves the file as it was.
  const std::vector<uint8_t> before = ui.platform.files[path];
  ui.tap(twill::kDown);  // Save the sound
  ui.tap(twill::kA);
  ui.tap(twill::kA);     // asks
  CHECK(ui.platform.files[path] == before);
  ui.tap(twill::kA);     // replaces
  CHECK(ui.platform.files[path] != before);
  // A track still called "Track N" takes the preset's name; a kit goes to kits/.
  t = ui.app.project().tracks[1];
  t.name = "Track 2";
  ui.app.history().change_track(1, t);
  ui.tap(twill::kUp);
  ui.tap(twill::kA);
  ui.tap(twill::kA);
  CHECK(ui.app.project().tracks[1].name == saved.name);
  ui.tap(twill::kB);
  ui.app.set_track(0);
  t = ui.app.project().tracks[0];
  t.instrument = twill::InstrumentType::Sampler;
  t.sampler.mode = twill::SamplerMode::Kit;
  ui.app.history().change_track(0, t);
  ui.step(0);
  ui.tap(twill::kDown);  // from Load (the row the selection was left on): Save the kit
  ui.tap(twill::kA);
  ui.tap(twill::kA);
  CHECK(ui.platform.files.count("kits/" + ui.app.project().tracks[0].name + ".twillkit") == 1);
}

// A sample the project stops using is freed once the engine has let go of it, and comes back when
// it's used again.
void test_ui_unused_samples_freed() {
  UiDriver ui;
  ui.audio = true;
  const std::string kick = "samples/Factory/36 Kick.wav", snare = "samples/Factory/38 Snare.wav";
  twill::Track t = ui.app.project().tracks[0];
  t.instrument = twill::InstrumentType::Sampler;
  t.sampler.sample = kick;
  ui.app.history().change_track(0, t);
  for (int i = 0; i < 5; ++i) ui.step(0);
  std::weak_ptr<const twill::SampleData> kick_data = ui.app.load_sample(kick);
  CHECK(!kick_data.expired());
  ui.app.audition(0, 60);  // a voice on it, which the change below must stop
  ui.step(0);
  t.sampler.sample = snare;
  ui.app.history().change_track(0, t);
  for (int i = 0; i < 80; ++i) ui.step(0);  // over a second
  CHECK(kick_data.expired());
  CHECK(ui.app.loaded_samples() >= 1);
  ui.tap(twill::kB, twill::kSelect);  // undo: the kick again, loaded again
  for (int i = 0; i < 5; ++i) ui.step(0);
  CHECK(ui.app.load_sample(kick) != nullptr);
  CHECK(ui.app.project().tracks[0].sampler.sample == kick);
}

void test_ui_lane_velocity_and_automation() {
  UiDriver ui;
  ui.tap(twill::kRight, twill::kSelect);  // roll, Kick clip, cursor on the first note
  ui.tap(twill::kDown, twill::kSelect);   // focus the lane strip (velocity)
  const int before = ui.clip().notes[0].velocity;
  ui.tap(twill::kUp);
  CHECK(ui.clip().notes[0].velocity == std::min(127, before + 4));
  ui.tap(twill::kB, twill::kSelect);
  CHECK(ui.clip().notes[0].velocity == before);
  // Holding Down repeats; the whole hold is one undo step.
  for (int i = 0; i < 30; ++i) ui.step(twill::kDown);
  ui.step(0);
  CHECK(ui.clip().notes[0].velocity < before - 4);
  ui.tap(twill::kB, twill::kSelect);
  CHECK(ui.clip().notes[0].velocity == before);

  // Switch the lane to Timbre in the clip panel, then raise it at the cursor: a point appears.
  ui.tap(twill::kUp, twill::kSelect);  // back to the notes
  ui.tap(twill::kRight);            // an empty cell, so X opens the clip panel
  ui.tap(twill::kX);
  CHECK(ui.app.inspector_open());
  CHECK(ui.go_to_row("Lane"));
  ui.tap(twill::kRight);   // Velocity -> Harmonics
  ui.tap(twill::kRight);   // -> Timbre
  ui.tap(twill::kX);
  ui.tap(twill::kDown, twill::kSelect);
  ui.tap(twill::kUp);
  const twill::Lane* lane = ui.clip().lane(twill::kParamTimbre);
  CHECK(lane && lane->points.size() == 1);
  CHECK(lane && std::fabs(lane->points[0].value - 0.52f) < 1e-4f);
}

// Menu, or Select + X, opens the settings of what the screen shows.
void test_ui_menu_opens_project() {
  UiDriver ui;
  ui.tap(twill::kMenu);  // the arrangement: the main menu
  CHECK(ui.app.inspector_title() == "Main menu");
  const float tempo = ui.app.project().tempo;
  CHECK(ui.go_to_row("Tempo"));
  ui.tap(twill::kRight);
  CHECK(ui.app.project().tempo == tempo + 1);
  const size_t placed = ui.app.project().tracks[0].arrangement.size();
  ui.tap(twill::kB);  // close
  CHECK(!ui.app.inspector_open());
  CHECK_MSG(ui.app.project().tracks[0].arrangement.size() == placed, "B closing the panel deleted a clip");
  // A second tap of Menu puts the panel away, as does B.
  ui.tap(twill::kMenu);
  CHECK(ui.app.inspector_open());
  ui.tap(twill::kMenu);
  CHECK(!ui.app.inspector_open());
  // About: version and build.
  ui.tap(twill::kMenu);
  CHECK(ui.go_to_row("About"));
  ui.tap(twill::kA);
  CHECK_MSG(ui.app.inspector_title() == "About Twill Studio", "panel \"%s\"", ui.app.inspector_title().c_str());
  ui.tap(twill::kMenu);  // from the About panel too
  CHECK(!ui.app.inspector_open());

  // The roll: Menu is the clip's panel, wherever the cursor is; its last row is the main menu.
  ui.tap(twill::kRight, twill::kSelect);  // the roll, cursor on the first note
  ui.tap(twill::kMenu);
  CHECK_MSG(ui.app.inspector_title() == "Clip", "panel \"%s\"", ui.app.inspector_title().c_str());
  CHECK(ui.app.inspector_fields().front().label == "Loop length");
  CHECK(ui.app.inspector_fields().back().label == "Main menu");
  ui.tap(twill::kUp);  // wraps to Main menu
  ui.tap(twill::kA);
  CHECK(ui.app.inspector_title() == "Main menu");
  ui.tap(twill::kMenu);  // still Menu's: a tap puts it away
  CHECK(!ui.app.inspector_open());
  // X on the note is still the note's panel; Select + X is Menu: the clip's panel, and again to
  // close it.
  ui.tap(twill::kX);
  CHECK(ui.app.inspector_title() == "1 note");
  ui.tap(twill::kB);
  ui.tap(twill::kX, twill::kSelect);
  CHECK_MSG(ui.app.inspector_title() == "Clip", "panel \"%s\"", ui.app.inspector_title().c_str());
  ui.tap(twill::kX, twill::kSelect);
  CHECK(!ui.app.inspector_open());
  // The sound view: the track's settings, from Menu and from Select + X; their last row is the main
  // menu.
  ui.tap(twill::kRight, twill::kSelect);
  ui.tap(twill::kMenu);
  CHECK(ui.app.inspector_open() && ui.app.inspector_title() != "Main menu" && ui.app.inspector_title() != "Clip");
  const std::string track_panel = ui.app.inspector_title();
  CHECK(ui.app.inspector_fields().back().label == "Main menu");
  ui.tap(twill::kMenu);
  CHECK(!ui.app.inspector_open());
  ui.tap(twill::kX, twill::kSelect);
  CHECK(ui.app.inspector_title() == track_panel);
  CHECK(ui.go_to_row("Main menu"));
  ui.tap(twill::kA);
  CHECK(ui.app.inspector_title() == "Main menu");
  ui.tap(twill::kX, twill::kSelect);
  CHECK(!ui.app.inspector_open());
  // The mixer and the arrangement: the main menu, from Select + X as from Menu.
  ui.tap(twill::kRight, twill::kSelect);
  ui.tap(twill::kX, twill::kSelect);
  CHECK(ui.app.inspector_title() == "Main menu");
  ui.tap(twill::kX, twill::kSelect);
  CHECK(!ui.app.inspector_open());
}

// In the arrangement, A + Y + Right plays a clip for longer, repeating its loop (which stays as
// it is); the clip panel's Fit loop then makes the loop that long, so it doesn't repeat.
void test_ui_arrange_no_repeat() {
  UiDriver ui;  // the cursor starts on the Kick's clip (one bar, played for eight)
  const twill::Placement pl = ui.app.project().tracks[0].arrangement[0];
  const twill::Clip* c = ui.app.project().find_clip(pl.clip_id);
  CHECK(c != nullptr);
  if (!c) return;
  const Tick loop = c->length;
  const size_t notes = c->notes.size();
  ui.step(twill::kA);
  ui.step(twill::kA | twill::kY);
  ui.step(twill::kA | twill::kY | twill::kRight);
  ui.step(twill::kA | twill::kY);
  ui.step(twill::kA);
  ui.step(0);
  const twill::Placement& now = ui.app.project().tracks[0].arrangement[0];
  CHECK_MSG(now.length == pl.length + 4 * Q, "plays %d", int(now.length));
  c = ui.app.project().find_clip(pl.clip_id);
  CHECK_MSG(c && c->length == loop, "loop %d", c ? int(c->length) : -1);  // repeats
  CHECK(ui.app.project().tracks[0].arrangement.size() == 1);  // Y didn't duplicate
  ui.tap(twill::kX);  // open it in the roll
  ui.tap(twill::kRight);  // an empty cell, so X opens the clip panel
  ui.tap(twill::kX);
  CHECK(ui.go_to_row("Fit loop"));
  ui.tap(twill::kA);
  c = ui.app.project().find_clip(pl.clip_id);
  CHECK_MSG(c && c->length == now.offset + now.length, "loop %d", c ? int(c->length) : -1);
  CHECK(c && c->notes.size() == notes);  // the notes stay
  ui.tap(twill::kX, twill::kSelect);  // close the panel
  ui.tap(twill::kB, twill::kSelect);  // one undo: the loop back
  ui.tap(twill::kB, twill::kSelect);  // and the length
  c = ui.app.project().find_clip(pl.clip_id);
  CHECK(c && c->length == loop && ui.app.project().tracks[0].arrangement[0].length == pl.length);
}

// A new clip stretched with A + Right gets a longer loop, not repeats; shrinking it leaves the loop,
// so stretching back shows the same notes. Each stretch is one undo step, loop and all.
void test_ui_arrange_stretch_extends() {
  UiDriver ui;
  const Tick bar = 4 * Q;
  const size_t before = ui.app.project().tracks[0].arrangement.size();
  // Past the end of the Kick's clips: a new clip there.
  Tick end = 0;
  for (const twill::Placement& p : ui.app.project().tracks[0].arrangement) end = std::max(end, p.start + p.length);
  for (int i = 0; i < int(end / bar) + 1; ++i) ui.tap(twill::kRight);
  ui.tap(twill::kA);
  const auto& arr = ui.app.project().tracks[0].arrangement;
  CHECK_MSG(arr.size() == before + 1, "%zu placements", arr.size());
  if (arr.size() != before + 1) return;
  const twill::Placement pl = arr.back();
  CHECK(pl.length == bar);
  ui.step(twill::kA);
  ui.step(twill::kA | twill::kRight);
  ui.step(twill::kA);
  ui.step(twill::kA | twill::kRight);
  ui.step(twill::kA);
  ui.step(0);
  const twill::Placement* now = nullptr;
  for (const twill::Placement& p : ui.app.project().tracks[0].arrangement)
    if (p.start == pl.start) now = &p;
  const twill::Clip* c = ui.app.project().find_clip(pl.clip_id);
  CHECK(now && c && now->length == 3 * bar && c->length == 3 * bar);
  // Shrink: the placement only.
  ui.step(twill::kA);
  ui.step(twill::kA | twill::kLeft);
  ui.step(twill::kA);
  ui.step(0);
  for (const twill::Placement& p : ui.app.project().tracks[0].arrangement)
    if (p.start == pl.start) now = &p;
  c = ui.app.project().find_clip(pl.clip_id);
  CHECK(now && c && now->length == 2 * bar && c->length == 3 * bar);
  // Undo the shrink, then the stretch (both bars, with the loop).
  ui.tap(twill::kB, twill::kSelect);
  ui.tap(twill::kB, twill::kSelect);
  for (const twill::Placement& p : ui.app.project().tracks[0].arrangement)
    if (p.start == pl.start) now = &p;
  c = ui.app.project().find_clip(pl.clip_id);
  CHECK_MSG(now && c && now->length == bar && c->length == bar, "plays %d, loop %d", now ? int(now->length) : -1,
            c ? int(c->length) : -1);
}

// A clip stretched or moved past the side of the view, with buttons or the pointer: the view follows
// its moving end (GitHub issue 4).
void test_ui_arrange_edge_follows() {
  using twill::PointerEvent;
  using twill::Tick;
  const Tick bar = 4 * twill::kTicksPerQuarter;
  auto in_view = [](twill::ArrangementView& arr, int track, int b) {
    const twill::Rect r = arr.bar_rect(track, b);
    return !r.empty() && r.right() <= arr.ruler_rect().right();
  };
  {
    UiDriver ui;
    twill::ArrangementView& arr = ui.app.arrangement();
    const auto& snare = ui.app.project().tracks[1].arrangement;
    CHECK(snare.size() == 1 && snare[0].start == 2 * bar);
    ui.tap(twill::kDown);
    ui.tap(twill::kRight);
    ui.tap(twill::kRight);
    CHECK(arr.cursor_bar() == 2 && arr.scroll_bar() == 0);
    // A + Right until it reaches well past the right side.
    ui.step(twill::kA);
    for (int i = 0; i < 24; ++i) {
      ui.step(twill::kA | twill::kRight);
      ui.step(twill::kA);
      const int last = int((snare[0].start + snare[0].length - 1) / bar);
      CHECK_MSG(in_view(arr, 1, last), "step %d: bar %d, view from %d", i, last, arr.scroll_bar());
    }
    ui.step(0);
    CHECK(snare[0].length > 20 * bar && arr.scroll_bar() > 0);
    // B + Left: its start in view as it goes.
    ui.step(twill::kB);
    ui.step(twill::kB | twill::kLeft);
    ui.step(twill::kB);
    CHECK(snare[0].start == bar && in_view(arr, 1, 1));
    ui.step(twill::kB | twill::kRight);
    ui.step(twill::kB);
    const int last = int((snare[0].start + snare[0].length - 1) / bar);
    CHECK(snare[0].start == 2 * bar && in_view(arr, 1, last));
    ui.step(0);
  }
  {
    // The pointer: its end taken past the right side and held there, the view scrolls and the clip
    // grows with it, a bar at a time; back from the side, it stops.
    UiDriver ui;
    twill::ArrangementView& arr = ui.app.arrangement();
    const auto& snare = ui.app.project().tracks[1].arrangement;
    ui.tap(twill::kLeft, twill::kL);  // zoomed out: twelve bars in view
    const Tick length = snare[0].length;
    const int end_bar = int((snare[0].start + length) / bar);
    const twill::Rect e = arr.bar_rect(1, end_bar);
    const int y = e.y + e.h / 2, right = arr.ruler_rect().right();
    CHECK(!e.empty());
    ui.pointer(PointerEvent::Down, e.x - 2, y);
    ui.step(0);
    ui.pointer(PointerEvent::Move, e.x + 20, y);
    ui.step(0);
    ui.pointer(PointerEvent::Move, right + 10, y);
    ui.step(0);
    const Tick reached = snare[0].length;
    for (int i = 0; i < 40; ++i) ui.step(0);  // 640 ms
    CHECK_MSG(arr.scroll_bar() >= 3 && snare[0].length >= reached + 3 * bar, "view from %d, %d bars",
              arr.scroll_bar(), int(snare[0].length / bar));
    CHECK(in_view(arr, 1, int((snare[0].start + snare[0].length - 1) / bar)));
    ui.pointer(PointerEvent::Move, (e.x + right) / 2, y);
    ui.step(0);
    const int view = arr.scroll_bar();
    for (int i = 0; i < 20; ++i) ui.step(0);
    CHECK(arr.scroll_bar() == view);
    ui.pointer(PointerEvent::Up, (e.x + right) / 2, y);
    ui.step(0);
    // One undo: back to how it was.
    ui.app.history().undo();
    CHECK(snare[0].length == length);
  }
}

// While A is held, Y previews: down, the stretched clip repeats its loop; up, its new bars are
// empty again. Letting go of A keeps whichever it is, as one undo step.
void test_ui_arrange_repeat_preview() {
  UiDriver ui;
  const Tick bar = 4 * Q;
  Tick end = 0;
  for (const twill::Placement& p : ui.app.project().tracks[0].arrangement) end = std::max(end, p.start + p.length);
  for (int i = 0; i < int(end / bar) + 1; ++i) ui.tap(twill::kRight);
  ui.tap(twill::kA);  // a new one-bar clip
  const twill::Placement pl = ui.app.project().tracks[0].arrangement.back();
  auto now = [&] {
    for (const twill::Placement& p : ui.app.project().tracks[0].arrangement)
      if (p.start == pl.start) return std::make_pair(p.length, ui.app.project().find_clip(p.clip_id)->length);
    return std::make_pair(Tick(-1), Tick(-1));
  };
  ui.step(twill::kA);
  ui.step(twill::kA | twill::kRight);
  ui.step(twill::kA);
  ui.step(twill::kA | twill::kRight);
  ui.step(twill::kA);
  CHECK(now() == std::make_pair(3 * bar, 3 * bar));  // extended
  ui.step(twill::kA | twill::kY);
  CHECK(now() == std::make_pair(3 * bar, bar));  // repeating
  ui.step(twill::kA);
  CHECK(now() == std::make_pair(3 * bar, 3 * bar));  // empty bars again
  ui.step(twill::kA | twill::kY);
  ui.step(twill::kY);  // A up first: repeating, kept
  ui.step(0);
  CHECK(now() == std::make_pair(3 * bar, bar));
  ui.tap(twill::kB, twill::kSelect);  // one undo: the clip as it was
  CHECK(now() == std::make_pair(bar, bar));
}

// Select all in the roll: Y + A, or the clip panel's row.
void test_ui_select_all() {
  UiDriver ui;
  ui.tap(twill::kRight, twill::kSelect);  // the roll, on the demo's first clip
  const size_t notes = ui.clip().notes.size();
  CHECK(notes > 1);
  // Y + A selects them all, without adding a note; B then deletes them all.
  ui.step(twill::kY);
  ui.step(twill::kY | twill::kA);
  ui.step(twill::kY);
  ui.step(0);
  CHECK(ui.clip().notes.size() == notes);
  ui.tap(twill::kB);
  CHECK_MSG(ui.clip().notes.empty(), "%zu of %zu notes left", ui.clip().notes.size(), notes);
  ui.tap(twill::kB, twill::kSelect);  // undo
  CHECK(ui.clip().notes.size() == notes);
}

// Choosing the chiptune engine plays a short preview, which ends: its voice is freed (it used to
// hold on forever, the engine's own envelope never decaying).
void test_ui_chiptune_preview_ends() {
  UiDriver ui;
  ui.audio = true;
  twill::Track t = ui.app.project().tracks[0];
  t.instrument = twill::InstrumentType::Macro;
  t.macro.engine = 6;
  ui.app.history().change_track(0, t);
  ui.app.step_sound(0, 1);  // string machine -> chiptune, with its preview note
  CHECK(ui.app.project().tracks[0].macro.engine == 7);
  bool sounded = false;
  for (int i = 0; i < 10; ++i) {
    ui.step(0);
    sounded |= ui.app.engine().active_voices() > 0;
  }
  CHECK(sounded);
  for (int i = 0; i < 600; ++i) ui.step(0);  // ten seconds
  CHECK_MSG(ui.app.engine().active_voices() == 0, "%d voices still playing", ui.app.engine().active_voices());
}

// A stepped setting reads and moves by its steps wherever it's shown: the sound view, a note's lock
// and a lane all use format_track_param and step_track_param.
void test_stepped_param_names() {
  twill::Track t;
  t.instrument = twill::InstrumentType::Macro;
  t.macro.engine = 7;
  float v = 0;
  for (int i = 0; i < 3; ++i) v = twill::step_track_param(t, twill::kParamHarmonics, v, 1, false, 0.01f);
  CHECK_MSG(twill::format_track_param(t, twill::kParamHarmonics, v) == "Minor", "%s",
            twill::format_track_param(t, twill::kParamHarmonics, v).c_str());
  CHECK(twill::format_track_param(t, twill::kParamHarmonics, 1) == "Major");
  CHECK(twill::format_track_param(t, twill::kParamTimbre, 0) == "Up, 1 octave");
  CHECK(twill::format_track_param(t, twill::kParamTimbre, twill::step_track_param(t, twill::kParamTimbre, 0, 1, true, 0.01f)) ==
        "Down, 1 octave");  // coarse: a direction at a time
  t.macro.engine = 14;  // chords: the chord, but Timbre is the inversion, a plain amount
  CHECK(twill::format_track_param(t, twill::kParamHarmonics, 1) == "Major");
  CHECK(twill::format_track_param(t, twill::kParamTimbre, 0.5f) == twill::format_param(twill::kParamTimbre, 0.5f));
  t.macro.engine = 8;
  CHECK(twill::format_track_param(t, twill::kParamHarmonics, 0.5f) == twill::format_param(twill::kParamHarmonics, 0.5f));
  CHECK(std::fabs(twill::step_track_param(t, twill::kParamHarmonics, 0.5f, 1, false, 0.01f) - 0.51f) < 1e-5f);
}

std::map<std::string, std::string> benchmark_fields(const std::string& line) {
  std::map<std::string, std::string> fields;
  std::istringstream input(line);
  std::string pair;
  while (input >> pair) {
    auto pos = pair.find('=');
    CHECK(pos != std::string::npos);
    fields[pair.substr(0, pos)] = pair.substr(pos + 1);
  }
  return fields;
}

void test_performance_benchmark() {
  UiDriver ui;
  auto& app = ui.app;
  auto& device = ui.platform;
  const auto original = twill::save_project(app.project());
  app.history().set_tempo(137);
  const auto edited = twill::save_project(app.project());
  const auto revision = app.history().revision();
  app.set_safe_audio(true);
  const auto settings = device.files.at("settings.txt");
  const auto block = device.opened_block;
  app.open_benchmark();
  ui.tap(twill::kRight);
  CHECK(ui.go_to_row("Audio buffer"));
  ui.tap(twill::kLeft);
  CHECK(ui.go_to_row("Live playback stress"));
  device.advance_ms(4000);
  ui.step(twill::kA);
  ui.step(0);
  CHECK(app.benchmarking());
  CHECK(device.files.at(twill::App::kAutosaveName) == original);
  float audio[2048]{};
  bool heard = false;
  auto play = [&] {
    device.audio_cb(device.audio_user, audio, device.audio_info().block_frames);
    for (float sample : audio) heard |= std::abs(sample) > 0.0001f;
  };
  auto restored = [&] {
    CHECK(app.safe_audio());
    CHECK(device.opened_block == block);
    CHECK(device.files.at("settings.txt") == settings);
    const auto before = app.engine().callbacks();
    play();
    CHECK(app.engine().callbacks() == before + 1);
    CHECK(app.inspector_fields().at(app.inspector_selection()).label == "Live playback stress");
  };
  for (int i = 0; i < 13; ++i) play();
  ui.step(twill::kB);
  restored();
  CHECK(app.history().revision() == revision);
  CHECK(twill::save_project(app.project()) == edited);
  CHECK(app.notice_open());
  ui.tap(twill::kA);
  CHECK(ui.go_to_row("Live playback stress"));
  ui.tap(twill::kA);
  heard = false;
  int calls = 0;
  auto ruler = [&] {
    std::vector<uint32_t> pixels;
    auto r = app.arrangement().ruler_rect();
    for (int y = r.y; y < r.bottom(); ++y) {
      auto row = ui.canvas.pixels() + y * ui.canvas.stride();
      pixels.insert(pixels.end(), row + r.x + r.w / 2, row + r.right());
    }
    return pixels;
  };
  std::vector<uint32_t> first;
  double balance = 0, energy = 0;
  while (app.benchmarking() && calls < 2000) {
    play();
    for (int j = 0; j < device.audio_info().block_frames * 2; j += 2) {
      balance += std::abs(audio[j + 1]) - std::abs(audio[j]);
      energy += std::abs(audio[j + 1]) + std::abs(audio[j]);
    }
    if (++calls % 16 == 0) ui.step(0);
    if (calls == 16) first = ruler();
    if (calls == 64) CHECK(ruler() != first);
    if (calls == 112) CHECK(ruler() == first);
    if (calls == 48) CHECK(balance > 0.04 * energy);
    if (calls == 96) CHECK(balance < -0.04 * energy);
    if (calls % 48 == 0) balance = energy = 0;
  }
  CHECK(heard);
  restored();
  CHECK(app.history().revision() == revision);
  CHECK(twill::save_project(app.project()) == edited);
  CHECK(device.files.at(twill::App::kAutosaveName) == edited);
  CHECK(app.notice_open());
  CHECK(app.notice_text().find('\n') == std::string::npos);
  int complete = 0, interrupted = 0;
  for (auto& file : device.files) {
    if (file.first.find("benchmarks/run-") != 0) continue;
    CHECK(std::count(file.second.begin(), file.second.end(), '\n') == 1);
    auto fields = benchmark_fields(std::string(file.second.begin(), file.second.end()));
    CHECK(fields["test"] == "live");
    if (fields["status"] == "complete") {
      CHECK(app.notice_text().find(file.first) != std::string::npos);
      CHECK(app.notice_text().find(fields["late"] + "/" + fields["renders"]) != std::string::npos);
      ++complete;
      CHECK(std::atoi(fields["renders"].c_str()) == calls);
      CHECK(std::atoi(fields["callbacks"].c_str()) == calls);
      CHECK(std::atoi(fields["actions"].c_str()) > 1);
    } else {
      ++interrupted;
      CHECK(fields["status"] == "incomplete");
      CHECK(std::atoi(fields["renders"].c_str()) == 13);
    }
  }
  CHECK(complete == 1 && interrupted == 1);
}

std::map<std::string, std::string> single_benchmark_report(const UiDriver& ui) {
  std::string report;
  int reports = 0;
  for (const auto& file : ui.platform.files) {
    const auto& name = file.first;
    if (name.find("benchmarks/run-") != 0 || name.substr(name.size() - 4) != ".txt") continue;
    ++reports;
    report.assign(file.second.begin(), file.second.end());
  }
  CHECK(reports == 1);
  CHECK(std::count(report.begin(), report.end(), '\n') == 1);
  return benchmark_fields(report);
}

void test_benchmark_start_stop() {
  UiDriver ui(true);
  ui.platform.quits_on_select_start = true;
  CHECK(!ui.app.audio_ok());
  ui.platform.audio_fails = false;
  ui.app.open_benchmark();
  CHECK(ui.go_to_row("Live playback stress"));
  ui.tap(twill::kA);
  CHECK(ui.app.benchmarking());
  CHECK(ui.app.audio_ok());
  ui.platform.audio_fails = true;
  twill::InputState stop{};
  stop.held = twill::kStart;
  CHECK(ui.app.frame(stop, ui.canvas));
  CHECK(!ui.app.benchmarking());
  CHECK(ui.app.notice_open());
  CHECK(!ui.app.audio_ok());
  CHECK(single_benchmark_report(ui)["status"] == "incomplete");
  const auto warning = ui.app.message_text();
  CHECK(!warning.empty());
  ui.tap(twill::kB);
  ui.platform.audio_fails = false;
  ui.tap(twill::kA);
  CHECK(ui.app.benchmarking());
  ui.tap(twill::kStart);
  CHECK(!ui.app.benchmarking());
  CHECK(ui.app.audio_ok());
  CHECK(ui.app.message_text() != warning);
}

void test_benchmark_forgets_a_finger_lifted_meanwhile() {
  using twill::PointerEvent;
  UiDriver ui;
  ui.pointer(PointerEvent::Down, 5, ui.canvas.height() - 1, 1, true, 1);
  ui.step(0);
  ui.app.open_benchmark();
  CHECK(ui.go_to_row("Live playback stress"));
  ui.tap(twill::kA);
  CHECK(ui.app.benchmarking());
  ui.pointer(PointerEvent::Up, 5, ui.canvas.height() - 1, 1, true, 1);
  ui.step(0);
  ui.app.stop_benchmark();
  ui.step(0);
  CHECK(ui.app.notice_open());
  ui.pause();
  ui.pointer(PointerEvent::Down, 500, 400, 1, true, 2);
  ui.step(0);
  CHECK(!ui.app.notice_open());
  ui.pointer(PointerEvent::Up, 500, 400, 1, true, 2);
  ui.pause();
  ui.tap(twill::kB);
  ui.pointer(PointerEvent::Down, 5, ui.canvas.height() - 1, 1, true, 3);
  ui.step(0);
  ui.app.open_benchmark();
  CHECK(ui.go_to_row("Live playback stress"));
  ui.pointer(PointerEvent::Up, 5, ui.canvas.height() - 1, 1, true, 3);
  ui.step(twill::kA);
  CHECK(ui.app.benchmarking());
  ui.app.stop_benchmark();
  ui.step(0);
  CHECK(ui.app.notice_open());
  ui.pause();
  ui.pointer(PointerEvent::Down, 500, 400, 1, true, 4);
  ui.step(0);
  CHECK(!ui.app.notice_open());
}

void test_ui_touch_bar_ends_its_undo_step_behind_the_browser() {
  using twill::PointerEvent;
  UiDriver ui;
  twill::Track sampler = ui.app.project().tracks[0];
  sampler.instrument = twill::InstrumentType::Sampler;
  ui.app.history().change_track(0, sampler);
  ui.app.show(twill::App::View::Instrument);
  ui.step(0);
  twill::InstrumentView& iv = ui.app.instrument();
  const int sample = iv.find_row("Sample"), start = iv.find_row("Start");
  CHECK(sample >= 0 && start >= 0);
  const twill::Rect bar = iv.value_bar_rect(start);
  const int x = bar.x + bar.w / 2, y = bar.y + bar.h / 2;
  ui.pointer(PointerEvent::Down, x, y, 1, true);
  ui.step(0);
  for (int i = 0; i < 64 && iv.selection() != sample; ++i) ui.tap(iv.selection() < sample ? twill::kDown : twill::kUp);
  ui.tap(twill::kA);
  CHECK(iv.browsing());
  ui.pointer(PointerEvent::Up, x, y, 1, true);
  ui.step(0);
  const float before = ui.app.project().tracks[2].macro.timbre;
  ui.app.history().set_track_param(1, twill::kParamTimbre, 0.125f);
  ui.app.history().set_track_param(2, twill::kParamTimbre, 0.875f);
  ui.app.history().undo();
  CHECK(ui.app.project().tracks[2].macro.timbre == before);
  CHECK(ui.app.project().tracks[1].macro.timbre == 0.125f);
}

void test_benchmark_remote_stop() {
  UiDriver ui;
  ui.app.open_benchmark();
  CHECK(ui.go_to_row("Live playback stress"));
  ui.tap(twill::kA);
  CHECK(ui.app.benchmarking());
  ui.app.stop_benchmark();
  ui.step(0);
  CHECK(!ui.app.benchmarking());
  CHECK(ui.app.notice_open());
  CHECK(single_benchmark_report(ui)["status"] == "incomplete");
}

void test_benchmark_controls() {
  UiDriver ui;
  ui.platform.quits_on_select_start = true;
  ui.app.open_benchmark();
  CHECK(ui.go_to_row("Live playback stress"));
  ui.tap(twill::kA);
  ui.app.stop_benchmark();
  ui.step(twill::kB);
  CHECK(ui.app.notice_open());
  CHECK(!ui.app.benchmarking());
  ui.tap(twill::kB);
  ui.tap(twill::kX, twill::kSelect);
  CHECK(!ui.app.inspector_open());
  ui.app.open_benchmark();
  CHECK(ui.go_to_row("Live playback stress"));
  ui.tap(twill::kA);
  twill::InputState quit{};
  quit.held = twill::kSelect | twill::kStart;
  CHECK(!ui.app.frame(quit, ui.canvas));
  CHECK(!ui.app.benchmarking());
}

void test_benchmark_live_drawing() {
  UiDriver ui;
  ui.app.open_benchmark();
  CHECK(ui.go_to_row("Live playback stress"));
  ui.tap(twill::kA);
  CHECK(ui.app.benchmarking());
  float audio[2048]{};
  ui.step(0);
  int top = 0, hints = 0, content = 0;
  for (int i = 0; i < 125; ++i) {
    for (int j = 0; j < 3; ++j) ui.platform.audio_cb(ui.platform.audio_user, audio, 256);
    ui.step(0);
    top += ui.drew_top_bar();
    hints += ui.drew_hint_bar();
    content += ui.drew_content();
  }
  CHECK(ui.app.benchmarking());
  CHECK(content > 30);
  CHECK_MSG(top >= 3 && top <= 20, "top bar redrawn %d times in 2 s", top);
  CHECK_MSG(hints == 0, "hint bar redrawn %d times in 2 s", hints);
}

void test_benchmark_stall() {
  UiDriver ui;
  ui.app.open_benchmark();
  CHECK(ui.go_to_row("Live playback stress"));
  ui.tap(twill::kA);
  float audio[512]{};
  for (int i = 0; i < 1600; ++i) ui.platform.audio_cb(ui.platform.audio_user, audio, 256);
  ui.step(0);
  CHECK(!ui.app.benchmarking());
  CHECK(ui.app.notice_open());
  auto fields = single_benchmark_report(ui);
  CHECK(fields["status"] == "incomplete");
  CHECK(fields["actions"] == "0");
}

void test_benchmark_calibration() {
  twill::Calibration c;
  const int first = c.level;
  CHECK(!c.record(9));
  CHECK(c.level == first);
  CHECK(!c.record(0));
  CHECK(c.level > first);
  const int next = c.level;
  CHECK(!c.record(2));
  CHECK(c.record(5));
  CHECK(c.level == next);
  twill::Calibration quiet;
  for (int i = 0; i < 100 && !quiet.exhausted(); ++i) CHECK(!quiet.record(0));
  CHECK(quiet.exhausted());
}

#ifndef __EMSCRIPTEN__
void test_benchmark_both() {
  struct Device : twill::NullPlatform {
    bool opened = false;
    bool audio_open(int rate, int block, twill::AudioCallback callback, void* context) override {
      opened = true;
      return NullPlatform::audio_open(rate, block, callback, context);
    }
    void audio_close() override { opened = false; }
    twill::AudioInfo audio_info() const override { return {audio_rate, opened_block, 3 * opened_block}; }
  } device;
  twill::App app(device);
  twill::Canvas screen;
  screen.resize(960, 544);
  device.write_file("benchmarks/stress-v1-safe.txt", {'3'});
  device.write_file("benchmarks/stress-v1-low.txt", {'6'});
  app.start();
  app.frame({}, screen);
  const auto original_buffer = device.opened_block;
  app.open_benchmark();
  auto select = [&](const char* name) {
    int i = 0;
    for (const auto& field : app.inspector_fields()) {
      if (field.label == name) {
        app.select_inspector_row(i);
        return;
      }
      ++i;
    }
    CHECK(false);
  };
  auto tap = [&](uint32_t button) {
    twill::InputState state{};
    state.held = button;
    app.frame(state, screen);
    app.frame({}, screen);
  };
  select("Workload");
  tap(twill::kRight);
  select("Audio buffer");
  tap(twill::kRight);
  select("Run both");
  tap(twill::kA);
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (app.benchmarking() && !device.opened && std::chrono::steady_clock::now() < deadline) {
    app.frame({}, screen);
    std::this_thread::yield();
  }
  CHECK(device.opened && device.opened_block != original_buffer);
  float audio[2048]{};
  const int block = device.opened_block;
  const unsigned expected = unsigned(8.192 * device.audio_rate / block + 0.5);
  for (unsigned i = 0; i < expected; ++i) {
    device.audio_cb(device.audio_user, audio, device.opened_block);
    if (i % 12 == 0) app.frame({}, screen);
  }
  const unsigned empty = 7;
  for (unsigned i = 0; i < empty; ++i) CHECK(device.queued_output.record(false));
  for (unsigned i = 1; i < expected; ++i) device.queued_output.record(true);
  app.frame({}, screen);
  CHECK(app.benchmarking());
  CHECK(device.queued_output.record(true));
  CHECK(!device.queued_output.record(false));
  screen.take_dirty();
  app.frame({}, screen);
  CHECK(!screen.take_dirty().empty());
  CHECK(!app.benchmarking());
  CHECK(!app.safe_audio());
  CHECK(device.opened && device.opened_block == original_buffer);
  const auto before = app.engine().callbacks();
  device.audio_cb(device.audio_user, audio, device.opened_block);
  CHECK(app.engine().callbacks() == before + 1);
  CHECK(app.notice_open());
  int rows = 0, reports = 0;
  for (const auto& file : device.files) {
    if (file.first.find("benchmarks/run-") != 0) continue;
    ++reports;
    CHECK(app.notice_text().find(file.first) != std::string::npos);
    std::istringstream report(std::string(file.second.begin(), file.second.end()));
    std::string line;
    while (std::getline(report, line)) {
      auto fields = benchmark_fields(line);
      CHECK(fields["workload"] == "stress-v1");
      CHECK(fields["mode"] == "Safe");
      CHECK(!fields["late"].empty());
      CHECK(std::atoi(fields["late"].c_str()) <= int(expected));
      CHECK(fields["level"] == "3");
      CHECK(fields["tracks"] == fields["level"]);
      CHECK(fields["status"] == "complete");
      CHECK(std::atoi(fields["renders"].c_str()) == int(expected));
      CHECK(app.notice_text().find(fields["late"] + "/" + fields["renders"]) != std::string::npos);
      if (++rows == 1) {
        CHECK(fields["test"] == "offline");
        CHECK(app.notice_text().find(fields["realtime_x"]) != std::string::npos);
        const double seconds = std::atof(fields["audio_s"].c_str());
        const double elapsed = std::atof(fields["elapsed_us"].c_str()) / 1e6;
        CHECK(std::abs(seconds * device.audio_rate - expected * block) < 0.5);
        CHECK(std::abs(std::atof(fields["realtime_x"].c_str()) - seconds / elapsed) < 0.00051);
        CHECK(std::atof(fields["elapsed_us"].c_str()) > 0);
      } else {
        CHECK(fields["test"] == "live");
        CHECK(app.notice_text().find(fields["empty"] + "/" + fields["callbacks"]) != std::string::npos);
        CHECK(std::atoi(fields["callbacks"].c_str()) == int(expected + empty));
        CHECK(std::atoi(fields["empty"].c_str()) == int(empty));
      }
    }
  }
  CHECK(reports == 1);
  CHECK(rows == 2);
  app.stop();
}
#endif

void test_ui_settings_order() {
  UiDriver ui;
  ui.tap(twill::kMenu);
  std::string got;
  for (const twill::InspectorField& f : ui.app.inspector_fields()) got += (got.empty() ? "" : ", ") + f.label;
  const std::string want = "Song, Name, New project, Load, Save, Render to WAV, Render stems, Music, Tempo, Time signature, Swing, "
                           "Swing on, Key, Scale, MIDI, Record from MIDI, MIDI clock, MIDI devices, Settings, Theme, New song "
                           "names, Output boost, Audio buffer, Voice limit, Help, Controls, About, Quit Twill";
  CHECK_MSG(got == want, "%s", got.c_str());
  CHECK(ui.app.inspector_title() == "Main menu");
  CHECK(ui.app.inspector_fields()[size_t(ui.app.inspector_selection())].label == "Name");  // past the heading
}

// Output boost: louder live playback (peaks still under the limiter's ceiling), kept in
// settings.txt; renders are as mixed.
void test_ui_output_boost() {
  UiDriver ui;
  ui.audio = true;
  const std::vector<float> plain = ui.app.render_offline(ui.app.project(), true);
  auto live_rms = [&] {
    std::vector<float> buf(2 * 48000);
    ui.app.engine().locate(0);
    ui.app.engine().play();
    for (int pos = 0; pos < 48000; pos += 256) ui.app.engine().render(&buf[size_t(pos) * 2], std::min(256, 48000 - pos));
    ui.app.engine().stop();
    for (int i = 0; i < 20; ++i) ui.app.engine().render(&buf[0], 256);  // let it stop
    double s = 0, peak = 0;
    for (float v : buf) s += double(v) * v, peak = std::max(peak, double(std::fabs(v)));
    CHECK(peak <= 1.0);
    return std::sqrt(s / buf.size());
  };
  const double before = live_rms();
  ui.tap(twill::kMenu);
  CHECK(ui.go_to_row("Output boost"));
  ui.tap(twill::kRight);
  ui.tap(twill::kRight);  // +6 dB
  CHECK(ui.app.output_boost_db() == 6);
  ui.tap(twill::kB);
  const double after = live_rms();
  CHECK_MSG(after > before * 1.5, "rms %.4f -> %.4f", before, after);
  // Renders are as mixed.
  const std::vector<float> again = ui.app.render_offline(ui.app.project(), true);
  CHECK(again.size() == plain.size() && again == plain);
  // Kept for the next start.
  twill::App next(ui.platform);
  next.start();
  CHECK(next.output_boost_db() == 6);
  next.stop();
  // The same setting in the mixer's effects panel (X).
  ui.app.show(twill::App::View::Mixer);
  ui.tap(twill::kX);
  CHECK(ui.go_to_row("Output boost"));
  ui.tap(twill::kLeft);
  CHECK(ui.app.output_boost_db() == 3);
  ui.tap(twill::kB);
}

// The battery from the kernel's power supplies: the supply of type Battery that reports a charge,
// not the USB or mains ones beside it (a handheld's axp2202-usb has a type and nothing else).
void test_power_supply() {
  auto write = [](const std::string& path, const std::string& text) {
    FILE* f = std::fopen(path.c_str(), "w");
    CHECK(f != nullptr);
    if (!f) return;
    std::fputs(text.c_str(), f);
    std::fclose(f);
  };
  const char* tmp = std::getenv("TMPDIR");
  std::string root = std::string(tmp && *tmp ? tmp : "/tmp") + "/twill-power-XXXXXX";
  CHECK(mkdtemp(&root[0]) != nullptr);
  auto supply = [&](const std::string& name, const std::string& type, const std::string& capacity,
                    const std::string& status) {
    const std::string dir = root + "/" + name;
    mkdir(dir.c_str(), 0755);
    write(dir + "/type", type + "\n");
    // An empty value means the file isn't there (not left over from the last call).
    if (!capacity.empty()) write(dir + "/capacity", capacity + "\n");
    else std::remove((dir + "/capacity").c_str());
    if (!status.empty()) write(dir + "/status", status + "\n");
    else std::remove((dir + "/status").c_str());
  };
  CHECK(!twill::read_power_supply(root).present);  // nothing there
  supply("axp2202-usb", "USB", "", "");
  CHECK(!twill::read_power_supply(root).present);  // no battery, just a supply
  supply("axp2202-battery", "Battery", "56", "Discharging");
  twill::PowerInfo p = twill::read_power_supply(root);
  CHECK(p.present && p.percent == 56 && !p.charging);
  supply("axp2202-battery", "Battery", "81", "Charging");
  p = twill::read_power_supply(root);
  CHECK(p.present && p.percent == 81 && p.charging);
  supply("axp2202-battery", "Battery", "100", "Full");
  p = twill::read_power_supply(root);
  CHECK(p.present && p.percent == 100 && !p.charging);
  supply("axp2202-battery", "Battery", "12", "Not charging");  // on the charger, but not taking any
  p = twill::read_power_supply(root);
  CHECK(p.present && p.percent == 12 && p.charging);
  supply("axp2202-battery", "Battery", "12", "Unknown");
  p = twill::read_power_supply(root);
  CHECK(p.present && !p.charging);
  supply("axp2202-battery", "Battery", "", "Discharging");  // a battery that won't say how full
  CHECK(!twill::read_power_supply(root).present);
  supply("axp2202-battery", "Battery", "250", "Discharging");  // nonsense
  CHECK(!twill::read_power_supply(root).present);
  supply("axp2202-battery", "Battery", "oops", "Discharging");
  CHECK(!twill::read_power_supply(root).present);
  supply("axp2202-battery", "Battery", "40", "");  // no status: not charging
  p = twill::read_power_supply(root);
  CHECK(p.present && p.percent == 40 && !p.charging);
  CHECK(!twill::read_power_supply(root + "/missing").present);

  // KNULLI's calibrated percentage (/tmp/battery.percent, from batteryplus) beats the gauge's own
  // figure (a handheld's said 51% where the home screen said 60%); charging is still the supply's.
  const std::string cal = root + ".percent";
  supply("axp2202-battery", "Battery", "51", "Discharging");
  write(cal, "60\n");
  p = twill::read_power_supply(root, cal);
  CHECK(p.present && p.percent == 60 && !p.charging);
  supply("axp2202-battery", "Battery", "51", "Charging");
  p = twill::read_power_supply(root, cal);
  CHECK(p.present && p.percent == 60 && p.charging);
  p = twill::read_power_supply(root);  // no file asked for: the gauge's
  CHECK(p.present && p.percent == 51);
  write(cal, "0\n");
  p = twill::read_power_supply(root, cal);
  CHECK(p.present && p.percent == 0);  // empty is a reading, not a missing one
  for (const char* bad : {"", "\n", "abc\n", "101\n", "-3\n", "60%\n", "6 0\n"}) {  // not a percentage: the gauge's
    write(cal, bad);
    p = twill::read_power_supply(root, cal);
    CHECK_MSG(p.present && p.percent == 51, "'%s' gave %d", bad, p.percent);
  }
  std::remove(cal.c_str());  // the daemon isn't running: the gauge's
  p = twill::read_power_supply(root, cal);
  CHECK(p.present && p.percent == 51);
  // A gauge that won't say, but the calibrated figure does.
  supply("axp2202-battery", "Battery", "", "Discharging");
  write(cal, "60\n");
  p = twill::read_power_supply(root, cal);
  CHECK(p.present && p.percent == 60);
  // It can't make a battery of a supply that isn't one, or of no supply at all.
  supply("axp2202-battery", "Mains", "", "");
  CHECK(!twill::read_power_supply(root, cal).present);
  CHECK(!twill::read_power_supply(root + "/missing", cal).present);
  std::remove(cal.c_str());

  // Clean up.
  for (const char* name : {"axp2202-usb", "axp2202-battery"})
    for (const char* file : {"type", "capacity", "status"}) std::remove((root + "/" + name + "/" + file).c_str());
  rmdir((root + "/axp2202-usb").c_str());
  rmdir((root + "/axp2202-battery").c_str());
  rmdir(root.c_str());
}

// TWILL_BATTERY: "56", "56,charging" or "none"; anything else isn't a setting.
void test_battery_hook() {
  bool set = false;
  twill::PowerInfo p = twill::parse_battery_hook("56", set);
  CHECK(set && p.present && p.percent == 56 && !p.charging);
  p = twill::parse_battery_hook("80,charging", set);
  CHECK(set && p.present && p.percent == 80 && p.charging);
  p = twill::parse_battery_hook("none", set);
  CHECK(set && !p.present);
  p = twill::parse_battery_hook("0", set);
  CHECK(set && p.present && p.percent == 0);
  for (const char* bad : {"", "abc", "101", "-5", "56,dancing", "56 charging", "56%"}) {
    twill::parse_battery_hook(bad, set);
    CHECK_MSG(!set, "'%s'", bad);
  }
  twill::parse_battery_hook(nullptr, set);
  CHECK(!set);
}

// What the top bar says: the percent, "+" ahead of it while charging, nothing without a reading.
void test_battery_label() {
  using twill::App;
  using twill::PowerInfo;
  CHECK(App::battery_label({true, 73, false}) == "73%");
  CHECK(App::battery_label({true, 100, false}) == "100%");
  CHECK(App::battery_label({true, 0, false}) == "0%");
  CHECK(App::battery_label({true, 80, true}) == "80%");
  CHECK(App::battery_label({false, 73, false}).empty());  // no battery
  CHECK(App::battery_label({true, -1, false}).empty());   // not known
  CHECK(App::battery_label({true, 101, false}).empty());
  CHECK(App::battery_label(PowerInfo{}).empty());
}

// The Battery setting: its row only where there's a battery, off to start with, kept for the next
// start, and the top bar's readout redrawn when the charge changes (asked every few seconds, not every frame).
void test_ui_battery() {
  using twill::App;
  {  // No battery here (a desktop, the browser): no row, and turning it on shows nothing.
    UiDriver ui;
    ui.tap(twill::kMenu);
    for (const twill::InspectorField& f : ui.app.inspector_fields()) CHECK(f.label != "Battery");
    ui.tap(twill::kB);
    ui.app.set_battery_shown(true);
    ui.step(0);
    CHECK(ui.app.battery_text().empty());
    // Switched on, the row stays, though nothing can be read: so it can be switched off again.
    ui.tap(twill::kMenu);
    CHECK(ui.go_to_row("Battery"));
    ui.tap(twill::kRight);
    CHECK(!ui.app.battery_shown());
    ui.tap(twill::kB);
  }
  UiDriver ui;
  ui.platform.power = {true, 56, false};
  CHECK(!ui.app.battery_shown());
  CHECK(ui.app.battery_text().empty());
  const int asked_while_off = ui.platform.power_asks;
  ui.platform.advance_ms(120000);
  ui.step(0);
  CHECK(ui.platform.power_asks == asked_while_off);  // off: never asked
  // The row is in the settings, after Output boost.
  ui.tap(twill::kMenu);
  std::string labels;
  for (const twill::InspectorField& f : ui.app.inspector_fields()) labels += f.label + ",";
  CHECK_MSG(labels.find("Output boost,Battery,") != std::string::npos, "%s", labels.c_str());
  CHECK(ui.go_to_row("Battery"));
  const auto value = [&] { return ui.app.inspector_fields()[size_t(ui.app.inspector_selection())].value(); };
  CHECK(value() == "Off");
  const auto top_bar = [&] {  // the top bar's pixels
    const int rows = 40;
    return std::vector<uint32_t>(ui.canvas.pixels(), ui.canvas.pixels() + size_t(rows) * size_t(ui.canvas.stride()));
  };
  ui.tap(twill::kB);
  ui.step(0);
  const std::vector<uint32_t> off_bar = top_bar();
  ui.tap(twill::kMenu);
  CHECK(ui.go_to_row("Battery"));
  ui.tap(twill::kRight);
  CHECK(value() == "Percent");
  CHECK(ui.app.battery_shown());
  CHECK(ui.app.battery_text() == "56%");
  ui.tap(twill::kB);
  ui.step(0);
  CHECK(top_bar() != off_bar);  // drawn
  // The charge falls: not noticed until the next poll, then shown.
  ui.platform.power = {true, 55, false};
  ui.platform.advance_ms(App::kBatteryPollUs / 1000 / 2);
  ui.step(0);
  CHECK(ui.app.battery_text() == "56%");
  ui.platform.advance_ms(App::kBatteryPollUs / 1000 / 2 + 1000);
  ui.step(0);
  CHECK(ui.app.battery_text() == "55%");
  const std::vector<uint32_t> on_battery_bar = top_bar();
  // Charging, and then low.
  ui.platform.power = {true, 55, true};
  ui.platform.advance_ms(App::kBatteryPollUs / 1000 + 1000);
  ui.step(0);
  CHECK(ui.app.battery_text() == "55%");
  CHECK(top_bar() != on_battery_bar);  // the bolt
  ui.platform.power = {true, App::kBatteryLow, false};
  ui.platform.advance_ms(App::kBatteryPollUs / 1000 + 1000);
  ui.step(0);
  CHECK(ui.app.battery_text() == "15%");
  // Nothing redrawn when nothing changed.
  ui.canvas.take_dirty();
  ui.platform.advance_ms(App::kBatteryPollUs / 1000 + 1000);
  ui.step(0);
  // The battery goes (unplugged from a dock that had one): the readout goes with it.
  ui.platform.power = {};
  ui.platform.advance_ms(App::kBatteryPollUs / 1000 + 1000);
  ui.step(0);
  CHECK(ui.app.battery_text().empty());
  ui.platform.power = {true, 90, false};
  ui.platform.advance_ms(App::kBatteryPollUs / 1000 + 1000);
  ui.step(0);
  CHECK(ui.app.battery_text() == "90%");
  // While REC shows, the readout gives way to it: the bar is as it is with the battery off.
  ui.app.toggle_recording();
  ui.step(0);
  const std::vector<uint32_t> rec_bar = top_bar();
  ui.app.set_battery_shown(false);
  ui.step(0);
  CHECK(top_bar() == rec_bar);
  ui.app.set_battery_shown(true);
  ui.step(0);
  CHECK(top_bar() == rec_bar);
  ui.app.toggle_recording();
  ui.step(0);
  CHECK(top_bar() != rec_bar);

  // Kept for the next start; and off stays out of settings.txt.
  {
    twill::App next(ui.platform);
    next.start();
    CHECK(next.battery_shown());
    next.stop();
  }
  ui.app.set_battery_shown(false);
  CHECK(ui.app.battery_text().empty());
  std::vector<uint8_t> bytes;
  CHECK(ui.platform.read_file("settings.txt", bytes));
  CHECK(std::string(bytes.begin(), bytes.end()).find("battery") == std::string::npos);
  twill::App again(ui.platform);
  again.start();
  CHECK(!again.battery_shown());
  again.stop();
}

// A settings value too long for its row is cut short with "...", never past the room it has.
void test_top_bar_stability() {
  UiDriver ui;
  const twill::Rect transport = ui.app.transport_rect();
  ui.app.project().tempo = 80;
  ui.app.invalidate_all();
  ui.step(0);
  const twill::Rect after_tempo = ui.app.transport_rect();
  CHECK(after_tempo.x == transport.x && after_tempo.w == transport.w);
  std::vector<float> buf(2 * 256);
  ui.app.engine().locate(9 * 4 * twill::kTicksPerQuarter);
  ui.app.engine().render(buf.data(), 256);
  ui.app.invalidate_all();
  ui.step(0);
  const twill::Rect after_position = ui.app.transport_rect();
  CHECK(after_position.x == transport.x && after_position.w == transport.w);
}

void test_playback_top_bar_redraws() {
  UiDriver ui;
  ui.tap(twill::kStart);
  ui.audio = true;
  ui.step(0);
  CHECK(ui.app.engine().playing());
  int beat = ui.app.engine().position() / Q, beats = 0, other = 0;
  for (int i = 0; i < 125; ++i) {
    ui.step(0);
    const int now = ui.app.engine().position() / Q;
    if (now != beat) {
      ++beats;
      CHECK(ui.drew_top_bar());
    } else if (ui.drew_top_bar()) {
      ++other;
    }
    beat = now;
  }
  CHECK(beats >= 3);
  CHECK_MSG(other <= 5, "%d redraws besides the beats in 2 s", other);
}

void test_playback_top_bar_is_current() {
  UiDriver ui;
  twill::Canvas whole;
  whole.resize(ui.canvas.width(), ui.canvas.height());
  const size_t bar = size_t(ui.app.content_rect().y) * size_t(ui.canvas.stride());
  std::vector<uint32_t> last;
  auto run = [&](const char* what, int steps) {
    for (int i = 0; i < steps; ++i) {
      ui.step(0);
      ui.app.invalidate_all();
      ui.app.frame({}, whole);
      last.assign(whole.pixels(), whole.pixels() + bar);
      CHECK_MSG(std::equal(last.begin(), last.end(), ui.canvas.pixels()), "%s, step %d", what, i);
    }
    return last;
  };
  auto& engine = ui.app.engine();
  ui.audio = true;
  const auto stopped = run("stopped", 2);
  ui.audio = false;
  ui.app.start_or_stop();
  run("start asked for", 1);
  CHECK(!engine.playing());
  ui.audio = true;
  const auto playing = run("playing", 80);
  CHECK(playing != stopped);
  engine.locate(5 * 4 * Q);
  CHECK(run("seek", 2) != playing);
  engine.locate(8 * 4 * Q - Q / 8);
  const auto end = run("loop end", 1);
  CHECK(run("loop", 15) != end);
  CHECK(engine.position() < Q);
  engine.stop();
  const auto stopped_again = run("stop", 2);
  CHECK(!engine.playing());
  engine.locate(3 * Q);
  const auto moved = run("seek while stopped", 2);
  CHECK(moved != stopped_again);
  ui.app.history().set_tempo(77);
  const auto tempo = run("tempo", 2);
  CHECK(tempo != moved);
  ui.app.toggle_recording();
  CHECK(run("recording", 2) != tempo);
  ui.app.toggle_recording();

  ui.app.project().midi_clock = twill::MidiClock::Follow;
  int64_t pulse = int64_t(ui.platform.micros());
  auto clock = [&](const char* what, int64_t pulse_us) {
    std::vector<uint32_t> shown;
    for (int i = 0; i < 150; ++i) {
      for (; pulse <= int64_t(ui.platform.micros()); pulse += pulse_us) {
        twill::MidiMessage m{0xF8, 0, 0};
        m.time_us = pulse;
        ui.platform.fake_midi.in.push_back(m);
      }
      shown = run(what, 1);
    }
    return shown;
  };
  const auto at_100 = clock("clock at 100", 25000);
  CHECK(at_100 != tempo);
  CHECK(clock("clock at 125", 20000) != at_100);
}

void test_playback_voices_full_shown() {
  UiDriver ui;
  for (int t = 0; t < 3; ++t) {
    twill::Track& track = ui.app.project().tracks[size_t(t)];
    track.voices = 8;
    twill::Clip* clip = ui.app.project().find_clip(track.arrangement[0].clip_id);
    clip->notes.clear();
    for (int i = 0; i < 8; ++i) {
      twill::Note n;
      n.id = clip->next_note_id++;
      n.length = clip->length;
      n.pitch = uint8_t(48 + 3 * i);
      clip->notes.push_back(n);
    }
    track.arrangement[0].start = 0;
  }
  ui.app.history().set_tempo(20);
  ui.step(0);
  ui.app.start_or_stop();
  ui.audio = true;
  const twill::Rect normal = ui.app.transport_rect();
  ui.step(0);
  ui.step(0);
  CHECK(ui.app.engine().voices_stolen() > 0);
  CHECK(ui.app.transport_rect().w > normal.w);
  int redraws = 0;
  uint32_t stolen = ui.app.engine().voices_stolen();
  for (int i = 0; i < 60; ++i) {
    ui.app.engine().live_note(i % 3, uint8_t(40 + i), 100);
    ui.step(0);
    redraws += ui.drew_top_bar();
  }
  CHECK(ui.app.engine().voices_stolen() > stolen + 5);
  CHECK(ui.app.transport_rect().w > normal.w);
  CHECK_MSG(redraws <= 4, "%d redraws in a second", redraws);
  ui.app.start_or_stop();
  for (int i = 0; i < 110; ++i) ui.step(0);
  CHECK(ui.app.transport_rect().w == normal.w);
  stolen = ui.app.engine().voices_stolen();
  for (int i = 0; i < 40 && ui.app.engine().voices_stolen() == stolen; ++i) {
    ui.app.engine().live_note(i % 3, uint8_t(40 + i), 100);
    ui.step(0);
  }
  CHECK(ui.app.engine().voices_stolen() > stolen);
  CHECK(ui.app.transport_rect().w > normal.w);
}

void test_top_bar_load_held() {
  UiDriver ui;
  ui.platform.advance_ms(500);
  ui.step(0);
  const std::string before = ui.app.top_bar_load_text();
  std::vector<float> buf(2 * 480000);
  ui.app.engine().render(buf.data(), 480000);
  const uint32_t slow = ui.app.engine().last_block_us();
  CHECK_MSG(slow >= 1000, "%u us", slow);
  ui.step(0);
  ui.audio = true;
  for (int i = 0; i < 29; ++i) {
    ui.app.invalidate_all();
    ui.step(0);
    CHECK(ui.app.top_bar_load_text() == before);
  }
  ui.step(0);
  ui.step(0);
  const std::string after = ui.app.top_bar_load_text();
  const double ms = std::atof(after.substr(after.find('/') + 1).c_str());
  CHECK_MSG(std::fabs(ms - slow / 1000.0) <= 0.51, "%s after a block of %u us", after.c_str(), slow);
}

void test_playback_draw_rate() {
  for (auto view : {twill::App::View::Arrangement, twill::App::View::Mixer}) {
    UiDriver full, capped;
    capped.platform.draw_interval_us = 1000000 / 30;
    for (UiDriver* ui : {&full, &capped}) {
      ui->app.show(view);
      ui->step(0);
      ui->app.start_or_stop();
      ui->audio = true;
      for (int i = 0; i < 3; ++i) ui->step(0);
    }
    const twill::Rect content = full.app.content_rect();
    auto same_content = [&] {
      for (int y = content.y; y < content.bottom(); ++y) {
        const size_t at = size_t(y) * size_t(full.canvas.stride());
        if (!std::equal(full.canvas.pixels() + at, full.canvas.pixels() + at + content.w, capped.canvas.pixels() + at))
          return false;
      }
      return true;
    };
    int full_draws = 0, capped_draws = 0, different = 0;
    for (int i = 0; i < 125; ++i) {
      full.step(0);
      capped.step(0);
      full_draws += full.drew_content();
      if (capped.drawn.empty()) continue;
      ++capped_draws;
      different += !same_content();
    }
    CHECK_MSG(capped_draws <= 61, "%d frames drawn in 2 s", capped_draws);
    CHECK_MSG(capped_draws >= 45, "%d frames drawn in 2 s", capped_draws);
    CHECK_MSG(full_draws > capped_draws, "%d and %d", full_draws, capped_draws);
    CHECK_MSG(different == 0, "%d of %d frames differ", different, capped_draws);

    for (int i = 0; i < 12; ++i) {
      capped.step(i % 3 ? 0 : twill::kDown);
      if (i % 3 == 0) CHECK(capped.drew_content());
      if (i % 3 < 2) CHECK(capped.drew_hint_bar());
    }
    for (float pan : {0.5f, -0.5f}) {
      capped.app.history().set_track_param(0, twill::kParamPan, pan);
      capped.step(0);
      CHECK(capped.drew_content());
    }

    capped.app.start_or_stop();
    capped.step(0);
    CHECK(!capped.app.engine().playing());
    CHECK(capped.drew_content());
    if (view == twill::App::View::Mixer) {
      for (int i = 0; i < 4; ++i) {
        capped.step(0);
        CHECK(capped.drew_content());
      }
    }
  }
}

void test_fit_text() {
  const twill::Font& f = twill::Font::get(twill::FontFace::CondensedBold, 16);
  CHECK(twill::fit_text(f, "Short", 500) == "Short");
  const std::string longer = "UMP: Studio Keys 37 MIDI 1, Roland A-49 MIDI 1, Through Port-0";
  const std::string fitted = twill::fit_text(f, longer, 120);
  CHECK_MSG(fitted.size() > 3 && fitted.compare(fitted.size() - 3, 3, "...") == 0 && f.measure(fitted.c_str()) <= 120,
            "\"%s\"", fitted.c_str());
  CHECK(longer.compare(0, fitted.size() - 3, fitted, 0, fitted.size() - 3) == 0);  // the start, kept
  CHECK(twill::fit_text(f, longer, 1).empty());
}

void test_ui_dark_mode_setting() {
  UiDriver ui;
  CHECK(!ui.app.dark_mode());
  ui.tap(twill::kMenu);   // settings
  CHECK(ui.go_to_row("Theme"));
  ui.tap(twill::kRight);  // dark
  CHECK(ui.app.dark_mode());
  CHECK(ui.platform.files.count("settings.txt") == 1);
  ui.tap(twill::kB);
  // A new start of the app reads it back.
  twill::App again(ui.platform);
  again.start();
  CHECK(again.dark_mode());
  again.stop();
}

void test_ui_move_and_clear_track() {
  UiDriver ui;
  ui.tap(twill::kLeft);  // Kick's header
  ui.tap(twill::kDown);  // Snare's
  CHECK(ui.app.track() == 1);
  ui.tap(twill::kX);     // Snare's settings, on Engine
  ui.tap(twill::kUp);    // Name,
  ui.tap(twill::kUp);    // then from the top round to the last rows: Main menu,
  ui.tap(twill::kUp);    // Clear track,
  ui.tap(twill::kUp);    // then Position
  const uint32_t colour = ui.app.project().tracks[1].colour;
  ui.tap(twill::kRight);  // one place down
  CHECK(ui.app.project().tracks[2].name == "Snare");
  CHECK(ui.app.project().tracks[1].name == "Hats");
  CHECK(ui.app.track() == 2);
  CHECK(ui.app.inspector_open());
  ui.tap(twill::kRight, twill::kR);  // to the end
  const int last = int(ui.app.project().tracks.size()) - 1;
  CHECK(ui.app.project().tracks[size_t(last)].name == "Snare");
  CHECK(ui.app.project().tracks[size_t(last)].colour == colour);  // its colour goes with it
  CHECK(ui.app.track() == last);
  ui.tap(twill::kDown);  // Clear track
  ui.tap(twill::kA);
  const twill::Track& t = ui.app.project().tracks[size_t(last)];
  CHECK(t.arrangement.empty());
  CHECK(t.name == "Synth");
  CHECK(t.colour == colour);
  // Clearing is one undo step, and so is each move.
  CHECK(ui.app.history().undo());
  CHECK(ui.app.project().tracks[size_t(last)].name == "Snare");
  CHECK(!ui.app.project().tracks[size_t(last)].arrangement.empty());
  CHECK(ui.app.history().undo());
  CHECK(ui.app.history().undo());
  CHECK(ui.app.project().tracks[1].name == "Snare");
  CHECK(ui.app.project().tracks[2].name == "Hats");
}

void test_ui_simple_wave() {
  UiDriver ui;
  auto track = [&]() -> const twill::Track& { return ui.app.project().tracks[0]; };
  for (int i = 0; i < 40 && track().instrument != twill::InstrumentType::Wave; ++i) ui.app.step_sound(0, 1);
  CHECK(track().instrument == twill::InstrumentType::Wave);
  ui.app.show(twill::App::View::Instrument);
  ui.step(0);
  twill::InstrumentView& iv = ui.app.instrument();
  const int row = iv.find_row("Shape");
  CHECK(row > 0);
  for (int i = 0; i < 40 && iv.selection() != row; ++i) ui.tap(twill::kDown);
  std::set<twill::WaveShape> seen;
  for (int i = 0; i < 4; ++i) {
    seen.insert(track().wave);
    ui.tap(twill::kRight);
  }
  CHECK(seen.size() == 4);
  ui.app.step_sound(0, 1);
  CHECK(track().instrument == twill::InstrumentType::MidiOut);
  ui.app.step_sound(0, -1);
  CHECK(track().instrument == twill::InstrumentType::Wave);
}

void test_ui_add_note_on_midi_out_track() {
  // Adding a note auditions it; on a MIDI Out track that is a MIDI note, not a synth voice.
  UiDriver ui;
  ui.audio = true;
  for (int i = 0; i < 40 && ui.app.project().tracks[0].instrument != twill::InstrumentType::MidiOut; ++i)
    ui.app.step_sound(0, 1);  // Kick: on through the list to MIDI out, the last sound
  CHECK(ui.app.project().tracks[0].instrument == twill::InstrumentType::MidiOut);
  ui.tap(twill::kX);  // open Kick's clip in the roll
  CHECK(ui.app.open_clip() != nullptr);
  const size_t before = ui.app.open_clip()->notes.size();
  ui.tap(twill::kRight);
  ui.tap(twill::kA);
  for (int i = 0; i < 60; ++i) ui.step(0);  // a second of audio with the audition sounding
  CHECK(ui.app.open_clip()->notes.size() == before + 1);
  // The audition went to the MIDI device: a note on, then its note off.
  int ons = 0, offs = 0;
  for (const twill::MidiMessage& m : ui.platform.fake_midi.sent) {
    ons += (m.status & 0xF0) == 0x90 && m.data2 > 0;
    offs += (m.status & 0xF0) == 0x80 || ((m.status & 0xF0) == 0x90 && m.data2 == 0);
  }
  CHECK(ons == 1);
  CHECK(offs == 1);
}

void test_ui_keyboard_into_midi_out_track() {
  // Notes from a device, played into a MIDI Out track, go out on the track's channel to the other
  // devices, never back to the one they came from; the engine plays nothing.
  UiDriver ui;
  for (int i = 0; i < 40 && ui.app.project().tracks[0].instrument != twill::InstrumentType::MidiOut; ++i)
    ui.app.step_sound(0, 1);
  twill::Track t = ui.app.project().tracks[0];
  t.midi_channel = 3;
  ui.app.history().change_track(0, t);
  ui.step(0);
  auto& midi = ui.platform.fake_midi;
  midi.sent.clear();
  midi.sent_except.clear();
  twill::MidiMessage on{0x90, 64, 100};
  on.source = 7;
  midi.in.push_back(on);
  ui.step(0);
  CHECK(midi.sent.size() == 1);
  CHECK(midi.sent[0].status == 0x93 && midi.sent[0].data1 == 64 && midi.sent[0].data2 == 100);
  CHECK(midi.sent_except[0] == 7);
  ui.app.set_track(1);  // the note off still goes where the note on went
  twill::MidiMessage off{0x80, 64, 0};
  off.source = 7;
  midi.in.push_back(off);
  ui.step(0);
  CHECK(midi.sent.size() == 2);
  CHECK(midi.sent[1].status == 0x83 && midi.sent[1].data1 == 64);
  CHECK(midi.sent_except[1] == 7);
}

// Made-up song names: two words, varied, fit for the name editor; X there makes up another; the
// setting can turn them off.
void test_ui_song_names() {
  std::set<std::string> seen;
  for (uint32_t i = 0; i < 200; ++i) {
    const std::string n = twill::song_name(i);
    seen.insert(n);
    const size_t space = n.find(' ');
    CHECK(space != std::string::npos && n.find(' ', space + 1) == std::string::npos);
    for (char c : n) CHECK(std::isalpha(static_cast<unsigned char>(c)) || c == ' ');
  }
  CHECK_MSG(seen.size() > 190, "%zu different names in 200", seen.size());
  CHECK(twill::song_name(42) == twill::song_name(42));

  UiDriver ui;
  ui.tap(twill::kDown);  // Snare row, bar 1 empty
  ui.tap(twill::kX);     // settings panel
  CHECK(ui.go_to_row("Name"));
  ui.tap(twill::kA);  // the name editor
  ui.tap(twill::kX);  // make one up
  ui.tap(twill::kA);
  CHECK_MSG(ui.app.project().name != "Demo" && ui.app.project().name.find(' ') != std::string::npos, "name \"%s\"",
            ui.app.project().name.c_str());
  ui.app.set_auto_names(false);
  ui.app.new_project();
  CHECK(ui.app.project().name == "Untitled");
  CHECK(ui.platform.files.count("settings.txt") == 1);
}

// L2 / R2 step through the views; a tap of L or R on its own changes nothing; Select + Up / Down
// choose the track in the sound view; Select + X opens and closes the settings panel.
void test_ui_shoulder_buttons() {
  using V = twill::App::View;
  UiDriver ui;
  CHECK(ui.app.view() == V::Arrangement);
  ui.tap(twill::kR2);
  CHECK(ui.app.view() == V::PianoRoll);
  const int track = ui.app.track();
  ui.tap(twill::kR);
  ui.tap(twill::kL);
  CHECK(ui.app.track() == track);  // L1 / R1 taps no longer change track
  CHECK(ui.app.view() == V::PianoRoll);
  ui.tap(twill::kR2);
  CHECK(ui.app.view() == V::Instrument);
  ui.tap(twill::kDown, twill::kSelect);
  CHECK(ui.app.track() == track + 1);
  ui.tap(twill::kUp, twill::kSelect);
  CHECK(ui.app.track() == track);
  ui.tap(twill::kR2);
  CHECK(ui.app.view() == V::Mixer);
  ui.tap(twill::kR2);
  CHECK(ui.app.view() == V::Arrangement);  // wraps round
  ui.tap(twill::kL2);
  CHECK(ui.app.view() == V::Mixer);
  ui.tap(twill::kX, twill::kSelect);
  CHECK(ui.app.inspector_open());
  ui.tap(twill::kX, twill::kSelect);
  CHECK(!ui.app.inspector_open());
}

void test_ui_x_and_y_in_sound_and_mixer() {
  // X in the sound view opens the track's settings; Y in the mixer plays the track's sound.
  using V = twill::App::View;
  UiDriver ui;
  ui.app.show(V::Instrument);
  ui.tap(twill::kX);
  CHECK(ui.app.inspector_open());
  ui.tap(twill::kX);
  CHECK(!ui.app.inspector_open());
  ui.app.show(V::Mixer);
  ui.audio = true;
  for (int i = 0; i < 4; ++i) ui.step(0);
  CHECK(ui.app.engine().active_voices() == 0);
  ui.tap(twill::kY);
  CHECK(ui.app.engine().active_voices() > 0);
}

void test_ui_playhead_redraws_cleanly() {
  // While playing, only the playhead's strip is redrawn each frame; that must leave the screen as a
  // full redraw would (the marker in the ruler once left a trail).
  using V = twill::App::View;
  for (V v : {V::Arrangement, V::PianoRoll}) {
    UiDriver ui;
    ui.app.show(v);
    ui.audio = true;
    ui.tap(twill::kStart);
    for (int i = 0; i < 90; ++i) ui.step(0);
    ui.audio = false;  // the playhead stays where it is
    ui.step(0);
    std::vector<uint32_t> partial(ui.canvas.pixels(), ui.canvas.pixels() + 1024 * 768);
    ui.app.invalidate_all();
    ui.step(0);
    std::vector<uint32_t> full(ui.canvas.pixels(), ui.canvas.pixels() + 1024 * 768);
    CHECK(partial == full);
  }
}

void test_ui_play_from_cursor() {
  // L or R + Start plays from the cursor, and the shoulder button's release doesn't change track.
  // Select + Start does nothing: it's left to the handhelds' "close the app" shortcut.
  UiDriver ui;
  ui.audio = true;
  ui.tap(twill::kRight, twill::kSelect);  // the roll
  for (int i = 0; i < 4; ++i) ui.tap(twill::kRight);  // a beat in
  const int track = ui.app.track();
  ui.tap(twill::kStart, twill::kR);
  ui.step(0);
  CHECK(ui.app.engine().playing());
  CHECK_MSG(ui.app.engine().position() >= Q, "played from %d", int(ui.app.engine().position()));
  CHECK(ui.app.track() == track);
  ui.tap(twill::kStart);  // stop
  CHECK(!ui.app.engine().playing());
  ui.tap(twill::kStart, twill::kSelect);
  ui.step(0);
  CHECK(!ui.app.engine().playing());
}

void test_keep_awake() {
  // The device is kept from dimming or sleeping while a song plays, and for five minutes after a
  // MIDI keyboard was last played; otherwise it's left to save its battery.
  UiDriver ui;
  ui.audio = true;
  CHECK(!ui.platform.awake);
  ui.tap(twill::kStart);
  ui.step(0);
  CHECK(ui.app.engine().playing() && ui.platform.awake);
  ui.tap(twill::kStart);  // stop
  ui.step(0);
  CHECK(!ui.platform.awake);
  ui.platform.fake_midi.in.push_back({0x90, 60, 100});
  ui.step(0);
  CHECK(ui.platform.awake);
  ui.platform.fake_midi.in.push_back({0x80, 60, 0});
  ui.step(0);
  ui.platform.advance_ms(301000);
  ui.step(0);
  CHECK(!ui.platform.awake);
  ui.tap(twill::kStart);
  ui.step(0);
  CHECK(ui.platform.awake);
  ui.app.stop();
  CHECK(!ui.platform.awake);
}

void test_audio_buffer_setting() {
  // Safe asks the platform for a longer buffer, reopening the audio, and is remembered.
  UiDriver ui;
  CHECK(!ui.app.safe_audio());
  ui.tap(twill::kMenu);
  CHECK(ui.go_to_row("Audio buffer"));
  ui.tap(twill::kRight);
  CHECK(ui.app.safe_audio());
  CHECK(ui.platform.opened_block == 1024);
  CHECK(ui.app.audio_buffer_text().rfind("Safe", 0) == 0);
  const auto it = ui.platform.files.find("settings.txt");
  CHECK(it != ui.platform.files.end() &&
        std::string(it->second.begin(), it->second.end()).find("audio=safe") != std::string::npos);
  ui.tap(twill::kRight);
  CHECK(!ui.app.safe_audio() && ui.platform.opened_block == 256);
  // Until chosen, it's what the platform suggests (Safe where PipeWire runs on a handheld), and
  // saving other settings doesn't fix it.
  twill::NullPlatform pw;
  pw.long_buffer = true;
  twill::App fresh(pw);
  fresh.start();
  CHECK(fresh.safe_audio() && pw.opened_block == 1024);
  fresh.set_dark_mode(!fresh.dark_mode());
  const auto s = pw.files.find("settings.txt");
  CHECK(s != pw.files.end() && std::string(s->second.begin(), s->second.end()).find("audio=") == std::string::npos);
  fresh.set_safe_audio(false);  // chosen: Low stays Low
  CHECK(!fresh.safe_audio() && pw.opened_block == 256);
  fresh.stop();

  UiDriver queued;
  queued.app.set_safe_audio(true);
  const int initial = queued.platform.opened_block;
  queued.platform.queued_frames = initial;
  queued.app.engine().play();
  queued.app.set_safe_audio(false);
  CHECK(queued.platform.opened_block == initial);
  queued.app.frame({}, queued.canvas);
  CHECK(queued.platform.opened_block == initial);
  queued.app.set_safe_audio(true);
  float audio[512];
  queued.app.engine().render(audio, 256);
  CHECK(queued.app.engine().playing());
  queued.app.set_safe_audio(false);
  CHECK(queued.platform.opened_block == initial);
  queued.app.set_safe_audio(true);
  queued.app.set_safe_audio(false);
  queued.app.engine().stop();
  queued.app.engine().render(audio, 256);
  queued.app.frame({}, queued.canvas);
  CHECK(queued.platform.opened_block < initial);
}

void test_ui_project_tempo() {
  UiDriver ui;
  ui.tap(twill::kDown);  // Snare: bar 1 is empty
  ui.tap(twill::kX);     // settings panel
  CHECK(ui.app.inspector_open());
  const float tempo = ui.app.project().tempo;
  CHECK(ui.go_to_row("Tempo"));
  ui.tap(twill::kRight);
  ui.tap(twill::kRight, twill::kR);
  CHECK(ui.app.project().tempo == tempo + 11);
}

void test_reused_pluck_starts_silent() {
  twill::MacroParams p;
  p.engine = 19;
  p.morph = 0.8f;
  p.decay = 0.8f;
  const auto peaks = [&](twill::PlaitsVoice& v) {
    p.note = 64;
    v.note_on();
    std::vector<float> result;
    for (int block = 0; block < 10; ++block) {
      float out[twill::PlaitsVoice::kBlockSize], peak = 0;
      v.render_main(p, out);
      for (const float x : out) peak = std::max(peak, std::fabs(x));
      result.push_back(peak);
    }
    return result;
  };
  twill::PlaitsVoice fresh, reused;
  fresh.seed_random(1);
  reused.seed_random(1);
  for (const float note : {45.0f, 52.0f, 57.0f}) {
    p.note = note;
    reused.note_on();
    float out[twill::PlaitsVoice::kBlockSize];
    for (int block = 0; block < 200; ++block) reused.render_main(p, out);
  }
  reused.silence_strings();
  const std::vector<float> expected = peaks(fresh), actual = peaks(reused);
  size_t block = 0;
  for (; block < expected.size() && expected[block] < 0.001f; ++block)
    CHECK_MSG(actual[block] < 0.001f, "block %d before the attack peaks at %.4f", int(block), actual[block]);
  CHECK(block > 0 && block < expected.size());
}

// The chiptune engine arpeggiates a held note at the set rate, and every note starts on its own
// pitch (the engine alone steps on from wherever the last note left it).
void test_chiptune_arpeggio() {
  // Frequency over [from, to) samples, from rising zero crossings.
  auto freq = [](const std::vector<float>& x, int from, int to) {
    int first = -1, last = -1, n = 0;
    for (int i = from + 1; i < to; ++i)
      if (x[size_t(i - 1)] < 0 && x[size_t(i)] >= 0) {
        if (first < 0) first = i;
        last = i;
        ++n;
      }
    return n > 1 ? (n - 1) * 48000.0 / (last - first) : 0.0;
  };
  auto near = [](double f, double want) { return std::fabs(std::log2(f / want)) < 0.03; };  // half a semitone
  twill::PlaitsVoice v;
  v.seed_random(1);
  twill::MacroParams p;
  p.engine = 7;
  p.note = 57;          // A3, 220 Hz
  p.harmonics = 1;      // the major chord: 0, 4 and 7 semitones
  p.timbre = 0;         // upwards, one octave
  p.morph = 0.25f;      // a plain pulse wave
  p.use_lpg = false;
  p.arp_step = 4800;    // a step every 0.1 s
  const int len = 4 * 4800;
  std::vector<float> out(static_cast<size_t>(len)), aux(static_cast<size_t>(len));
  v.note_on();
  v.render(p, out.data(), aux.data(), len);
  // The arpeggio runs over the chord's three notes and starts again.
  const double root = 220, steps[] = {root, root * std::pow(2, 4 / 12.0), root * std::pow(2, 7 / 12.0), root};
  for (int i = 0; i < 4; ++i) {
    const double f = freq(out, i * 4800 + 600, i * 4800 + 4400);
    CHECK_MSG(near(f, steps[i]), "step %d: %.1f Hz, wanted %.1f", i, f, steps[i]);
  }
  // A new note starts on its root, not on the next step.
  v.note_off();
  v.render(p, out.data(), aux.data(), 240);
  v.note_on();
  v.render(p, out.data(), aux.data(), 4800);
  CHECK_MSG(near(freq(out, 600, 4400), root), "next note: %.1f Hz", freq(out, 600, 4400));
  // With the low-pass gate (the default amplifier), a released note dies away like any other.
  {
    twill::PlaitsVoice w;
    twill::MacroParams q;
    q.engine = 7;
    q.note = 60;
    q.arp_step = 4800;
    q.decay = 0.25f;     // about 0.9 s to -60 dB
    std::vector<float> o(48000), x(48000);
    w.note_on();
    w.render(q, o.data(), x.data(), 4800);
    double held = 0;
    for (int i = 2400; i < 4800; ++i) held = std::max(held, double(std::fabs(o[size_t(i)])));
    w.note_off();
    w.render(q, o.data(), x.data(), 48000);
    double tail = 0;
    for (int i = 43200; i < 48000; ++i) tail = std::max(tail, double(std::fabs(o[size_t(i)])));
    CHECK_MSG(held > 0.05 && tail < 0.001, "held %.3f, 0.9 s after release %.4f", held, tail);
  }
  // Without a rate it holds the note.
  p.arp_step = 0;
  v.note_off();
  v.render(p, out.data(), aux.data(), 240);
  v.note_on();
  v.render(p, out.data(), aux.data(), len);
  CHECK_MSG(near(freq(out, 3 * 4800 + 600, 3 * 4800 + 4400), root), "held: %.1f Hz", freq(out, 3 * 4800 + 600, 3 * 4800 + 4400));
}

void test_wavetable_batch_edits() {
  twill::Project p = make_project();
  p.tracks[0].voices = 4;
  auto& m = p.tracks[0].macro;
  m.engine = 13;
  twill::Engine reference(16), candidate(16);
  candidate.start_workers(2, nullptr, nullptr, true);
  float a[4096], b[4096];
  float maximum = 0;
  for (int step = 0; step < 12; ++step) {
    m.timbre = float(step % 3) * 0.5f;
    m.harmonics = float(step % 5) * 0.25f;
    m.morph = 1 - m.timbre;
    m.fm_amount = step % 4 == 2 ? 0.2f : 0;
    m.output = step % 4 == 3 ? twill::MacroOutput::Aux : twill::MacroOutput::Main;
    for (auto* engine : {&reference, &candidate}) {
      engine->submit(twill::build_snapshot(p, 16, step + 1));
      if (step % 4 == 0)
        for (int key : {48, 55, 60, 67}) engine->live_note(0, uint8_t(key), 103);
      if (step % 4 == 3) engine->live_note(0, 67, 0);
    }
    for (int frames : {2048, 1024, 701, 13, 2048, 1024, 2048}) {
      reference.render(a, frames);
      candidate.render(b, frames);
      CHECK(std::memcmp(a, b, 2 * frames * sizeof(float)) == 0);
      CHECK(reference.active_voices() == candidate.active_voices());
      CHECK(reference.take_track_peak(0) == candidate.take_track_peak(0));
      for (int i = 0; i < frames * 2; ++i) maximum = std::max(maximum, std::fabs(a[i]));
    }
  }
  CHECK(maximum > 0);
}

void test_factory_wave_coefficients() {
  constexpr int length = 128;
  constexpr int stride = length + 4;
  static_assert(WAV_INTEGRATED_WAVES_SIZE % stride == 0);
  for (int base = 0; base < WAV_INTEGRATED_WAVES_SIZE; base += stride) {
    for (int i = 0; i < length; ++i) {
      const auto* wave = plaits::wav_integrated_waves + base + i;
      const int a = wave[0], b = wave[1], c = wave[2], d = wave[3];
      const int twice_linear = c - a;
      const int twice_quadratic = 2 * a - 5 * b + 4 * c - d;
      const int twice_cubic = d - a + 3 * (b - c);
      for (int coefficient : {twice_linear, -twice_quadratic, twice_cubic})
        CHECK(coefficient >= INT16_MIN && coefficient <= INT16_MAX);
    }
  }
}

void test_wavetable_storage() {
  alignas(16) uint8_t memory[4096] = {};
  stmlib::BufferAllocator allocator(memory, sizeof memory);
  plaits::WavetableEngine engine;
  engine.Init(&allocator);
  const size_t remaining = allocator.free();
  auto* next = allocator.Allocate<uint8_t>(remaining);
  std::fill_n(next, remaining, 0x5a);
  engine.LoadUserData(nullptr);
  CHECK(std::all_of(next, next + remaining, [](uint8_t x) { return x == 0x5a; }));
}

void test_pluck_batch_releases() {
  auto p = make_project();
  auto& t = p.tracks[0];
  t.voices = 3;
  twill::Engine reference(16), batched(16);
  batched.start_workers(2, nullptr, nullptr, true);
  float a[4096], b[4096];
  float high = 0;
  for (int step = 0; step < 24; ++step) {
    t.pan = float(step % 9 - 4) * 0.25f;
    t.macro.engine = step == 11 ? 6 : step == 18 ? 13 : 19;
    t.macro.output = step % 7 == 6 ? twill::MacroOutput::Aux : twill::MacroOutput::Main;
    t.macro.harmonics = step % 5 == 4 ? 0.94f : 0.46f;
    t.macro.morph_amount = step % 8 == 3 ? 0.3f : 0;
    for (auto* engine : {&reference, &batched}) {
      engine->collect_garbage();
      engine->submit(twill::build_snapshot(p, 16, step + 1));
      if (step % 3 == 0)
        for (int pitch : {43, 52, 65}) engine->live_note(0, uint8_t(pitch), 110);
      if (step % 3 == 1) engine->live_note(0, 52, 0);
      if (step % 3 == 2)
        for (int pitch : {43, 65}) engine->live_note(0, uint8_t(pitch), 0);
    }
    for (int frames : {1024, 2048, 960, 1024, 701, 11, 1, 960, 2048}) {
      reference.render(a, frames);
      batched.render(b, frames);
      CHECK(std::memcmp(a, b, 2 * frames * sizeof(float)) == 0);
      CHECK(reference.active_voices() == batched.active_voices());
      CHECK(reference.take_track_peak(0) == batched.take_track_peak(0));
      const float peak = reference.take_master_peak();
      CHECK(peak == batched.take_master_peak());
      high = std::max(high, peak);
    }
  }
  CHECK(high > 0);
}

void test_automated_batches() {
  twill::Project p;
  p.tempo = 133;
  p.loop = true;
  p.loop_end = 3 * Q + 77;
  const int engines[] = {8, 13, 19, 0};
  for (int i = 0; i < 4; ++i) {
    twill::Track t;
    t.voices = 3;
    t.macro.engine = engines[i];
    t.send_reverb = i == 3 ? 0.4f : 0;
    p.tracks.push_back(t);
    twill::Clip& c = p.add_clip(i, 2 * Q);
    c.notes = {note_at(0, uint8_t(48 + i), Q), note_at(Q / 2 + i * 9, 55, Q / 3), note_at(Q, 63, Q)};
    c.notes[1].probability = 60;
    p.tracks[size_t(i)].arrangement.push_back(twill::Placement{0, c.id, 0, 4 * Q});
  }
  auto automate = [&](int track, twill::ParamId id, float from, float to) {
    twill::Lane lane;
    lane.param = id;
    lane.set_point(0, from);
    lane.set_point(Q, to);
    lane.set_point(2 * Q - 1, from);
    p.clips[size_t(track)].lanes.push_back(lane);
  };
  automate(0, twill::kParamTimbre, 0.1f, 0.9f);
  automate(0, twill::kParamLevel, 0.3f, 1.0f);
  automate(1, twill::kParamPan, -1.0f, 1.0f);
  automate(1, twill::kParamSendDelay, 0.0f, 0.6f);
  automate(2, twill::kParamMasterLevel, 0.4f, 1.0f);
  automate(2, twill::kParamReverbSize, 0.2f, 0.8f);
  auto modulate = [&](int track, int slot, twill::ModType type, twill::ParamId dest, twill::LfoShape shape,
                      bool retrigger, bool sync) {
    twill::Modulator& m = p.tracks[size_t(track)].mods[slot];
    m.type = type;
    m.dest = dest;
    m.shape = shape;
    m.rate = 0.8f;
    m.retrigger = retrigger;
    m.sync = sync;
  };
  modulate(0, 0, twill::ModType::Lfo, twill::kParamMorph, twill::LfoShape::Random, true, false);
  modulate(1, 0, twill::ModType::Lfo, twill::kParamPitch, twill::LfoShape::Random, false, false);
  modulate(1, 1, twill::ModType::Velocity, twill::kParamTimbre, twill::LfoShape::Sine, true, false);
  modulate(2, 0, twill::ModType::Envelope, twill::kParamHarmonics, twill::LfoShape::Sine, true, false);
  modulate(3, 0, twill::ModType::Lfo, twill::kParamMorph, twill::LfoShape::Sine, false, true);
  modulate(3, 1, twill::ModType::KeyTrack, twill::kParamHarmonics, twill::LfoShape::Sine, true, false);
  twill::Engine reference(9), batched(9);
  reference.start_workers(0, nullptr, nullptr, true);
  batched.start_workers(2, nullptr, nullptr, true);
  float a[4096], b[4096];
  float high = 0;
  int rendered = 0;
  for (int step = 0; step < 12; ++step) {
    p.tracks[3].level = 0.3f + 0.05f * float(step);
    for (auto* engine : {&reference, &batched}) {
      engine->collect_garbage();
      engine->submit(twill::build_snapshot(p, 16, uint64_t(step + 1)));
      if (step == 0) engine->play();
      if (step == 7) engine->locate(Q + 13);
      if (step == 9) engine->set_tempo_override(171);
    }
    for (int frames : {1024, 2048, 701, 1024, 11, 1, 960}) {
      for (int at = 0; at < frames;) {
        const int grid = std::min(12 - (rendered + at) % 12, frames - at);
        reference.render(a + 2 * at, grid);
        at += grid;
      }
      rendered += frames;
      batched.render(b, frames);
      CHECK(std::memcmp(a, b, 2 * size_t(frames) * sizeof(float)) == 0);
      CHECK(reference.position() == batched.position());
      const float peak = reference.take_master_peak();
      CHECK(peak == batched.take_master_peak());
      high = std::max(high, peak);
    }
  }
  CHECK(high > 0);
}

void fft(std::vector<std::complex<double>>& x) {
  const size_t n = x.size();
  if (n == 1) return;
  std::vector<std::complex<double>> even(n / 2), odd(n / 2);
  for (size_t i = 0; i < n / 2; ++i) even[i] = x[2 * i], odd[i] = x[2 * i + 1];
  fft(even);
  fft(odd);
  for (size_t i = 0; i < n / 2; ++i) {
    const std::complex<double> turned = std::polar(1.0, -2 * M_PI * double(i) / double(n)) * odd[i];
    x[i] = even[i] + turned;
    x[i + n / 2] = even[i] - turned;
  }
}

std::vector<double> magnitudes(const std::vector<float>& audio, size_t from, size_t size) {
  std::vector<std::complex<double>> x(size);
  for (size_t i = 0; i < size; ++i)
    x[i] = double(audio[from + i]) * (0.5 - 0.5 * std::cos(2 * M_PI * double(i) / double(size))) * 4.0 / double(size);
  fft(x);
  std::vector<double> out(size / 2);
  for (size_t i = 0; i < out.size(); ++i) out[i] = std::abs(x[i]);
  return out;
}

double loudest_unmasked_db(const std::vector<float>& exact, const std::vector<float>& played) {
  constexpr size_t size = 2048;
  constexpr int bands = 25;
  auto bark = [](double hz) { return 13 * std::atan(0.00076 * hz) + 3.5 * std::atan(hz * hz / (7500.0 * 7500.0)); };
  double worst = -200;
  for (size_t from = 2 * size; from + size <= exact.size(); from += size / 2) {
    const std::vector<double> a = magnitudes(exact, from, size), b = magnitudes(played, from, size);
    double signal[bands] = {}, change[bands] = {};
    for (size_t i = 0; i < a.size(); ++i) {
      const int band = std::min(bands - 1, int(bark(double(i) * 48000 / double(size))));
      signal[band] += a[i] * a[i];
      change[band] += (a[i] - b[i]) * (a[i] - b[i]);
    }
    for (int band = 0; band < bands; ++band) {
      double masked = 0;
      for (int by = 0; by < bands; ++by)
        masked += signal[by] * std::pow(10.0, (band >= by ? -10.0 * (band - by) : -27.0 * (by - band)) / 10);
      const double audible = masked * std::pow(10.0, -1.6) + 1e-10;
      worst = std::max(worst, 10 * std::log10((change[band] + 1e-20) / audible));
    }
  }
  return worst;
}

twill::Project one_held_note(int engine) {
  twill::Project p;
  p.tempo = 120;
  twill::Track t;
  t.voices = 1;
  t.level = 0.6f;
  t.macro.engine = engine;
  t.macro.harmonics = 0.3f;
  t.tone.amp_mode = 1;
  p.tracks.push_back(t);
  twill::Clip& c = p.add_clip(0, 8 * Q);
  c.notes = {note_at(0, 48, 8 * Q - 10)};
  p.tracks[0].arrangement.push_back(twill::Placement{0, c.id, 0, 8 * Q});
  return p;
}

void play_exact_and_batched(const twill::Project& p, int blocks, std::vector<float>& exact, std::vector<float>& batched) {
  twill::Engine unbatched(9), helped(9);
  helped.start_workers(2, nullptr, nullptr, true);
  float out[2048];
  for (auto [engine, audio] : {std::pair{&unbatched, &exact}, std::pair{&helped, &batched}}) {
    audio->clear();
    engine->submit(twill::build_snapshot(p, 16, 1));
    engine->play();
    for (int block = 0; block < blocks; ++block) {
      engine->render(out, 1024);
      for (int i = 0; i < 1024; ++i) audio->push_back((out[2 * i] + out[2 * i + 1]) / 2);
    }
  }
}

void test_batched_modulation_sounds_exact() {
  std::vector<float> exact, batched;
  struct Case {
    int engine;
    twill::ParamId dest;
    float depth;
  };
  for (const Case& c : {Case{13, twill::kParamTimbre, 0.4f}, Case{13, twill::kParamMorph, 0.4f},
                        Case{19, twill::kParamMorph, 0.3f}, Case{10, twill::kParamTimbre, 0.4f},
                        Case{8, twill::kParamTimbre, 0.4f}, Case{8, twill::kParamPitch, 0.02f},
                        Case{8, twill::kParamCutoff, 0.3f}}) {
    twill::Project p = one_held_note(c.engine);
    twill::Track& t = p.tracks[0];
    if (c.dest == twill::kParamCutoff) {
      t.tone.filter = twill::FilterType::LowPass;
      t.tone.cutoff = 0.55f;
      t.tone.resonance = 0.7f;
    }
    t.mods[0].type = twill::ModType::Lfo;
    t.mods[0].dest = c.dest;
    t.mods[0].depth = c.depth;
    t.mods[0].rate = 0.8f;
    play_exact_and_batched(p, 60, exact, batched);
    const double unmasked = loudest_unmasked_db(exact, batched);
    if (unmasked >= 0) std::printf("engine %d parameter %d: %.1f dB above masking\n", c.engine, int(c.dest), unmasked);
    CHECK(unmasked < 0);
  }
}

void test_batched_automation_settles() {
  std::vector<float> exact, batched;
  double worst = -200;
  for (int k = 0; k < 6; ++k) {
    twill::Project p = one_held_note(13);
    twill::Lane lane;
    lane.param = twill::kParamTimbre;
    lane.set_point(0, 0.6f);
    lane.set_point(Q, 0.65f + 0.0137f * float(k));
    lane.set_point(8 * Q - 1, 0.65f + 0.0137f * float(k));
    p.clips[0].lanes.push_back(lane);
    play_exact_and_batched(p, 30, exact, batched);
    double error = 0, signal = 0;
    for (size_t i = 24000 + 960; i < 24000 + 960 + 960; ++i) {
      error += std::pow(double(exact[i]) - double(batched[i]), 2);
      signal += double(exact[i]) * double(exact[i]);
    }
    CHECK(signal > 0);
    worst = std::max(worst, 10 * std::log10((error + 1e-20) / signal));
  }
  if (worst >= -80) std::printf("%.1f dB away 20 ms after the automation stops\n", worst);
  CHECK(worst < -80);
}

void test_pluck_string_continuity() {
  twill::PlaitsVoice reference, candidate;
  twill::MacroParams p;
  constexpr int n = twill::PlaitsVoice::kBlockSize;
  float main[n], aux[n], actual[n], other[n];
  for (int i = 0; i < 15000; ++i) {
    const int phase = i % 2500;
    if (i % 233 == 0) {
      reference.note_on();
      candidate.note_on();
      p.note = float(28 + (i / 233) % 54);
    }
    p.engine = phase < 2350 ? 19 : phase < 2400 ? 6 : phase < 2450 ? 13 : 19;
    p.harmonics = phase < 1800 ? 0.5f : phase < 2000 ? 0.97f : phase < 2100 ? 0.13f : 0.71f;
    p.morph = 0.1f + float(i / 2500) * 0.1f;
    p.timbre = float(i / 2500) * 0.2f;
    reference.render(p, main, aux, n);
    if (p.engine == 19 && phase % 109 < 102) {
      candidate.render_main(p, actual);
    } else {
      candidate.render(p, actual, other, n);
      CHECK(std::memcmp(aux, other, sizeof aux) == 0);
    }
    CHECK(std::memcmp(main, actual, sizeof main) == 0);
  }
}

void test_pad_register_changes() {
  twill::PlaitsVoice whole, split;
  twill::MacroParams p;
  constexpr int n = twill::PlaitsVoice::kBlockSize;
  float main[n], aux[n], actual[n], other[n];
  float maximum = 0;
  for (int model : {6, 13, 6}) {
    p.engine = model;
    for (int pitch : {43, 107, 69, 119, 41}) {
      p.note = float(pitch);
      p.harmonics = float(pitch % 11) / 10;
      whole.note_on();
      split.note_on();
      for (int i = 0; i < 112; ++i) {
        p.morph = float(i % 23) / 22;
        whole.render(p, main, aux, n);
        if (i % 3 == 0) {
          split.render_main(p, actual);
        } else {
          split.render(p, actual, other, 1);
          split.render(p, actual + 1, other + 1, n - 1);
          CHECK(std::memcmp(aux, other, sizeof aux) == 0);
        }
        CHECK(std::memcmp(main, actual, sizeof main) == 0);
        for (float sample : main) maximum = std::max(maximum, std::fabs(sample));
      }
    }
  }
  CHECK(maximum > 0);
}

void test_main_output_continuity() {
  twill::PlaitsVoice reference, candidate;
  twill::MacroParams p;
  p.note = 53.75f;
  p.timbre_amount = 0.37f;
  p.morph_amount = -0.21f;
  p.fm_amount = 0.14f;
  constexpr int n = twill::PlaitsVoice::kBlockSize;
  float main[n], aux[n], actual[n], other[n];
  for (int model : {19, 13, 6, 8, 11, 19}) {
    p.engine = model;
    for (int i = 0; i < 256; ++i) {
      if (i == 0 || i == 77 || i == 200) {
        reference.note_on();
        candidate.note_on();
      }
      if (i == 121) {
        reference.note_off();
        candidate.note_off();
      }
      reference.render(p, main, aux, n);
      if (i < 210) {
        candidate.render_main(p, actual);
      } else {
        candidate.render(p, actual, other, 5);
        candidate.render(p, actual + 5, other + 5, n - 5);
        CHECK(std::memcmp(aux, other, sizeof aux) == 0);
      }
      CHECK(std::memcmp(main, actual, sizeof main) == 0);
    }
  }
}

// With the ADSR as the amplifier, the FM, timbre and morph amounts follow the ADSR, not the
// internal decay envelope: Decay changes nothing, and the ADSR's level does.
void test_adsr_drives_modulation_amounts() {
  auto render = [](float decay, float envelope) {
    twill::PlaitsVoice v;
    v.seed_random(1);
    twill::MacroParams p;
    p.engine = 8;
    p.note = 48;
    p.decay = decay;
    p.timbre_amount = p.morph_amount = 0.8f;
    p.fm_amount = 0.4f;
    p.use_lpg = false;
    p.envelope = envelope;
    std::vector<float> out(24000), aux(24000);
    v.note_on();
    v.render(p, out.data(), aux.data(), int(out.size()));
    return out;
  };
  CHECK(render(0.1f, 0.7f) == render(0.9f, 0.7f));
  CHECK(render(0.5f, 0.2f) != render(0.5f, 0.9f));
}

// The audio load: measured around every callback, as a share of the time its block lasts.
void test_audio_load() {
  twill::NullPlatform platform(1024, 768, 2);
  twill::App app(platform);
  app.start();
  CHECK(app.engine().load_highest() == 0);
  CHECK(app.engine().last_block_us() == 0);
  std::vector<float> buf(2 * 512);
  for (int i = 0; i < 20; ++i) app.engine().render(buf.data(), 512);
  const float avg = app.engine().load_average(), peak = app.engine().take_load_peak();
  CHECK(avg > 0 && peak > 0 && peak <= app.engine().load_highest());
  CHECK(app.engine().last_block_us() > 0);
  CHECK(app.engine().take_load_peak() == 0);  // taking it starts it again
  CHECK(app.load_text().find("%, peaks ") != std::string::npos);
  app.stop();
}

void test_load_label() {
  using twill::App;
  CHECK(App::load_label(0.0f, 0.0f) == "0%/0ms");
  CHECK(App::load_label(0.43f, 12.0f) == "43%/12ms");
  CHECK(App::load_label(1.43f, 12.4f) == "143%/12ms");
}

void test_render_trace_summary() {
  const std::string text =
      "budget 100\n"
      "scenario serial workers 1\n"
      "block 0 0 80\nstage 0 setup 0 5\nstage 0 master 5 80\n"
      "block 1 80 180\nstage 1 setup 80 85\nstage 1 master 85 180\n"
      "block 2 180 300\nstage 2 setup 180 185\nstage 2 master 185 300\n"
      "worker 0 busy 0 80\nworker 0 busy 80 180\nworker 0 busy 180 300\n"
      "scenario overlap workers 2\n"
      "worker 0 busy 0 60\nworker 0 wait 60 100\n"
      "worker 1 wait 0 20\nworker 1 busy 20 100\n";
  twill::perf::TraceTape tape;
  std::string error;
  CHECK_MSG(twill::perf::parse_trace_tape(text, tape, error), "%s", error.c_str());
  CHECK(tape.scenarios.size() == 2);
  if (tape.scenarios.size() == 2) {
    const twill::perf::ScenarioSummary serial = twill::perf::summarize(tape.scenarios[0]);
    CHECK(serial.blocks == 3);
    CHECK(serial.misses == 1);
    CHECK(serial.excess == 20);
    CHECK(serial.median == 100);
    CHECK(serial.p95 == 120);
    CHECK(serial.p99 == 120);
    CHECK(serial.max == 120);
    CHECK(serial.elapsed == 300);
    CHECK(serial.busy == 300);
    CHECK(serial.idle == 0);
    const twill::perf::ScenarioSummary overlap = twill::perf::summarize(tape.scenarios[1]);
    CHECK(overlap.blocks == 0);
    CHECK(overlap.busy == 140);
    CHECK(overlap.wait == 60);
    CHECK(overlap.idle == 60);
    CHECK(overlap.elapsed == 100);
  }
  twill::perf::TraceScenario percentiles;
  percentiles.name = "percentiles";
  percentiles.workers = 1;
  percentiles.budget = 100;
  uint64_t at = 0;
  for (int i = 0; i < 20; ++i) {
    const uint64_t duration = i < 18 ? 80 : (i == 18 ? 100 : 200);
    percentiles.events.push_back(twill::perf::TraceEvent{twill::perf::TraceKind::Block, twill::perf::TraceStage::Setup,
                                                         uint64_t(i), 0, at, at + duration});
    at += duration;
  }
  const twill::perf::ScenarioSummary ranked = twill::perf::summarize(percentiles);
  CHECK(ranked.median == 80);
  CHECK(ranked.p95 == 100);
  CHECK(ranked.p99 == 200);
  CHECK(ranked.max == 200);
  twill::perf::TraceScenario even;
  even.name = "even";
  even.workers = 1;
  even.budget = 100;
  at = 0;
  uint64_t even_block = 0;
  for (uint64_t duration : {80, 90, 100, 120}) {
    even.events.push_back(twill::perf::TraceEvent{twill::perf::TraceKind::Block, twill::perf::TraceStage::Setup,
                                                  even_block++, 0, at, at + duration});
    at += duration;
  }
  CHECK(twill::perf::summarize(even).median == 90);
  twill::perf::TraceTape zero;
  const std::string zero_late =
      "budget 100\n"
      "scenario zero workers 1\n"
      "block 0 0 20\n"
      "stage 0 setup 0 5\n"
      "stage 0 dispatch 5 20\n"
      "stage 0 schedule 5 5\n"
      "worker 0 busy 0 20\n"
      "worker 0 wait 0 0\n";
  CHECK_MSG(twill::perf::parse_trace_tape(zero_late, zero, error), "%s", error.c_str());
  twill::perf::TraceTape round_trip;
  CHECK_MSG(twill::perf::parse_trace_tape(twill::perf::format_trace(tape), round_trip, error), "%s", error.c_str());
  CHECK(round_trip.scenarios.size() == 2);
  if (round_trip.scenarios.size() == 2) {
    CHECK(twill::perf::summarize(round_trip.scenarios[0]).misses == 1);
    CHECK(twill::perf::summarize(round_trip.scenarios[1]).busy == 140);
  }
  twill::perf::TraceRecorder recorder(2);
  const twill::perf::TraceEvent event;
  CHECK(recorder.record(event));
  CHECK(recorder.record(event));
  CHECK(!recorder.record(event));
  CHECK(recorder.size() == 2);
  CHECK(recorder.lost() == 1);
  twill::perf::TraceTape rejected;
  const std::string stage_gap =
      "budget 100\n"
      "scenario gap workers 1\n"
      "block 0 0 80\nstage 0 setup 0 5\nstage 0 master 6 80\n"
      "worker 0 busy 0 80\n";
  CHECK(!twill::perf::parse_trace_tape(stage_gap, rejected, error));
  const std::string unknown_worker =
      "budget 100\n"
      "scenario worker workers 1\n"
      "block 0 0 80\nstage 0 setup 0 80\n"
      "worker 3 busy 0 80\n";
  CHECK(!twill::perf::parse_trace_tape(unknown_worker, rejected, error));
  CHECK(error.find("unknown worker") != std::string::npos);
  const std::string worker_gap =
      "budget 100\n"
      "scenario gap workers 1\n"
      "block 0 0 80\nstage 0 setup 0 80\n"
      "worker 0 busy 0 40\nworker 0 busy 41 80\n";
  CHECK(!twill::perf::parse_trace_tape(worker_gap, rejected, error));
  CHECK(error.find("worker interval gap") != std::string::npos);
  const std::string orphan_stage =
      "budget 100\n"
      "scenario orphan workers 1\n"
      "block 0 0 80\nstage 0 setup 0 80\nstage 7 dispatch 80 90\n"
      "worker 0 busy 0 90\n";
  CHECK(!twill::perf::parse_trace_tape(orphan_stage, rejected, error));
  CHECK(error.find("unknown block") != std::string::npos);
  const std::string duplicate_block =
      "budget 100\n"
      "scenario duplicate workers 1\n"
      "block 0 0 80\n"
      "stage 0 setup 0 80\n"
      "block 0 0 80\n"
      "worker 0 busy 0 80\n";
  CHECK(!twill::perf::parse_trace_tape(duplicate_block, rejected, error));
  CHECK(error.find("duplicate block") != std::string::npos);
  const std::string block_gap =
      "budget 100\n"
      "scenario gap workers 1\n"
      "block 1 0 80\n"
      "stage 1 setup 0 80\n"
      "worker 0 busy 0 80\n";
  CHECK(!twill::perf::parse_trace_tape(block_gap, rejected, error));
  CHECK(error.find("gap in its block ids") != std::string::npos);
  const std::string short_worker =
      "budget 100\n"
      "scenario short workers 1\n"
      "block 0 0 80\n"
      "stage 0 setup 0 80\n"
      "worker 0 busy 0 40\n";
  CHECK(!twill::perf::parse_trace_tape(short_worker, rejected, error));
  CHECK(error.find("does not account for every worker tick") != std::string::npos);
  std::string too_many_events = "budget 100\nscenario big workers 1\n";
  for (int i = 0; i < 4097; ++i) too_many_events += "worker 0 busy 0 1\n";
  CHECK(!twill::perf::parse_trace_tape(too_many_events, rejected, error));
  CHECK(error.find("more than 4096 events") != std::string::npos);
  std::string too_many_scenarios = "budget 100\n";
  for (int i = 0; i < 4097; ++i) too_many_scenarios += "scenario s" + std::to_string(i) + " workers 1\n";
  CHECK(!twill::perf::parse_trace_tape(too_many_scenarios, rejected, error));
  CHECK(error.find("more than 4096 scenarios") != std::string::npos);
  std::string too_many_lines;
  for (int i = 0; i < 8193; ++i) too_many_lines += "#\n";
  CHECK(!twill::perf::parse_trace_tape(too_many_lines, rejected, error));
  CHECK(error.find("more than 8192 lines") != std::string::npos);
}

void test_ui_track_names() {
  UiDriver ui;
  ui.tap(twill::kLeft);  // Kick's header
  ui.tap(twill::kX);     // its settings, on Engine
  ui.tap(twill::kUp);    // Name
  ui.tap(twill::kRight);  // the next part name after Kick
  CHECK(ui.app.project().tracks[0].name == "Snare");
  ui.tap(twill::kB, twill::kSelect);  // a rename is undoable
  CHECK(ui.app.project().tracks[0].name == "Kick");
  ui.tap(twill::kA);  // spell one out
  CHECK(!ui.app.inspector_open());
  ui.tap(twill::kY);  // the cursor is past the end: nothing to delete
  ui.tap(twill::kLeft);
  ui.tap(twill::kY);  // "Kic"
  ui.tap(twill::kA);  // done: back in the panel
  CHECK(ui.app.project().tracks[0].name == "Kic");
  CHECK(ui.app.inspector_open());
  ui.tap(twill::kA);
  ui.tap(twill::kX);  // a part name in place of the draft
  ui.tap(twill::kB);  // cancel keeps the old name
  CHECK(ui.app.project().tracks[0].name == "Kic");
  ui.tap(twill::kA);
  ui.tap(twill::kX);  // "Kic" isn't a part name, so the list starts again: Drums
  ui.tap(twill::kA);
  CHECK(ui.app.project().tracks[0].name == "Drums");
  // Part names match whatever their case, and the list goes round.
  CHECK(twill::App::next_role_name("bass", 1) == "Sub");
  CHECK(twill::App::next_role_name("Drums", -1) == "FX");
}

// The pointer's gestures: a click is a tap, two quick ones a double tap; moving past the slop is a
// drag; a finger held still is a long press, and two fingers pan.
void test_pointer_gestures() {
  using twill::Gesture;
  using twill::PointerEvent;
  twill::PointerTracker t;
  uint64_t now = 1000000;
  auto ev = [](PointerEvent::Type type, int x, int y, bool touch = false, int id = 0) {
    PointerEvent e;
    e.type = type;
    e.source = touch ? PointerEvent::Touch : PointerEvent::Mouse;
    e.id = id;
    e.x = x;
    e.y = y;
    return e;
  };
  // The gestures but the presses, which go into `presses`.
  std::vector<Gesture> presses;
  auto run = [&](std::vector<PointerEvent> evs, uint64_t ms = 16) {
    now += ms * 1000;
    t.update(evs, now, 4);
    std::vector<Gesture> rest;
    presses.clear();
    for (const Gesture& x : t.gestures()) (x.kind == Gesture::Press ? presses : rest).push_back(x);
    return rest;
  };
  auto g = run({ev(PointerEvent::Down, 10, 10), ev(PointerEvent::Move, 12, 11), ev(PointerEvent::Up, 12, 11)});
  CHECK(g.size() == 1 && g[0].kind == Gesture::Tap && g[0].taps == 1 && g[0].x == 10);
  CHECK(presses.size() == 1 && presses[0].x == 10 && presses[0].taps == 1);
  g = run({ev(PointerEvent::Down, 11, 10), ev(PointerEvent::Up, 11, 10)}, 100);
  CHECK(g.size() == 1 && g[0].kind == Gesture::Tap && g[0].taps == 2);
  CHECK(presses.size() == 1 && presses[0].taps == 2);  // the press knows it's a double already
  g = run({ev(PointerEvent::Down, 11, 10), ev(PointerEvent::Up, 11, 10)}, 1000);
  CHECK(g.size() == 1 && g[0].taps == 1);  // too late for a double

  g = run({ev(PointerEvent::Down, 100, 100), ev(PointerEvent::Move, 110, 100)});
  CHECK(g.size() == 2 && g[0].kind == Gesture::DragStart && g[0].x == 100 && g[1].kind == Gesture::Drag && g[1].dx == 10);
  g = run({ev(PointerEvent::Move, 115, 104)});
  CHECK(g.size() == 1 && g[0].kind == Gesture::Drag && g[0].dx == 5 && g[0].dy == 4 && g[0].start_x == 100);
  g = run({ev(PointerEvent::Up, 115, 104)});
  CHECK(g.size() == 1 && g[0].kind == Gesture::DragEnd);

  // A finger: the same slop would be a drag for a mouse, not for a finger.
  g = run({ev(PointerEvent::Down, 50, 50, true, 7), ev(PointerEvent::Move, 58, 50, true, 7), ev(PointerEvent::Up, 58, 50, true, 7)}, 1000);
  CHECK(g.size() == 1 && g[0].kind == Gesture::Tap && g[0].touch());
  // Held still: a long press, then a drag that says it began with one, and no tap at the end.
  run({ev(PointerEvent::Down, 50, 50, true, 7)}, 1000);
  g = run({}, 500);
  CHECK(g.size() == 1 && g[0].kind == Gesture::LongPress);
  g = run({ev(PointerEvent::Move, 90, 50, true, 7)});
  CHECK(g.size() == 2 && g[1].kind == Gesture::Drag && g[1].long_press);
  g = run({ev(PointerEvent::Up, 90, 50, true, 7)});
  CHECK(g.size() == 1 && g[0].kind == Gesture::DragEnd);
  // Two fingers: a pan by their middle, and no tap from the first.
  run({ev(PointerEvent::Down, 100, 100, true, 1)});
  g = run({ev(PointerEvent::Down, 200, 100, true, 2)});
  CHECK(g.size() == 1 && g[0].kind == Gesture::Cancel);
  g = run({ev(PointerEvent::Move, 100, 120, true, 1), ev(PointerEvent::Move, 200, 120, true, 2)});
  int dy = 0;
  for (const Gesture& x : g) {
    CHECK(x.kind == Gesture::Pan);
    dy += x.dy;
  }
  CHECK(dy == 20);
  g = run({ev(PointerEvent::Up, 100, 120, true, 1), ev(PointerEvent::Up, 200, 120, true, 2)});
  CHECK(g.empty());
  auto pans = [](const std::vector<Gesture>& all) {
    int dx = 0, dy = 0, pinches = 0;
    for (const Gesture& x : all) {
      dx += x.dx;
      dy += x.dy;
      pinches += x.kind == Gesture::Pinch;
    }
    return std::vector<int>{dx, dy, pinches};
  };
  run({ev(PointerEvent::Down, 100, 100, true, 1), ev(PointerEvent::Down, 200, 100, true, 2)});
  run({ev(PointerEvent::Up, 200, 100, true, 2)});
  CHECK(run({ev(PointerEvent::Down, 500, 400, true, 3)}).empty());
  CHECK((pans(run({ev(PointerEvent::Move, 100, 100, true, 1)})) == std::vector<int>{0, 0, 0}));
  run({ev(PointerEvent::Down, 700, 100, true, 4)});
  CHECK(run({ev(PointerEvent::Up, 100, 100, true, 1)}).empty());
  CHECK((pans(run({ev(PointerEvent::Move, 500, 400, true, 3)})) == std::vector<int>{0, 0, 0}));
  run({ev(PointerEvent::Cancel, 500, 400, true, 3), ev(PointerEvent::Cancel, 700, 100, true, 4)});

  // The wheel passes straight through.
  PointerEvent w = ev(PointerEvent::Wheel, 5, 6);
  w.wheel_y = -1.5f;
  g = run({w});
  CHECK(g.size() == 1 && g[0].kind == Gesture::Wheel && g[0].wheel_y == -1.5f && g[0].x == 5);
}

// The pointer in the top bar and the panels: a view's tab shows it, the transport starts and stops;
// a panel's row is selected by a tap and does its job on the next; a sideways drag changes a value;
// the wheel moves through the rows; a tap off the panel, or a right-click, puts it away.
void test_ui_pointer_panels() {
  UiDriver ui;
  ui.audio = true;
  ui.click(ui.app.tab_rect(twill::App::View::Mixer));
  CHECK(ui.app.view() == twill::App::View::Mixer);
  ui.click(ui.app.tab_rect(twill::App::View::Arrangement));
  CHECK(ui.app.view() == twill::App::View::Arrangement);
  ui.click(ui.app.transport_rect());
  ui.step(0);
  CHECK(ui.app.engine().playing());
  ui.pause();
  ui.click(ui.app.transport_rect());
  ui.step(0);
  CHECK(!ui.app.engine().playing());
  ui.audio = false;

  ui.tap(twill::kLeft);  // Kick's header
  ui.tap(twill::kX);     // its settings
  CHECK(ui.app.inspector_open());
  const int first = ui.app.inspector_selection();
  // The next row that isn't a heading and changes a value.
  int row = -1;
  for (int i = first + 1; i < int(ui.app.inspector_fields().size()); ++i) {
    const auto& f = ui.app.inspector_fields()[size_t(i)];
    if (!f.heading && f.adjust && !f.press && !ui.app.inspector_row_rect(i).empty()) {
      row = i;
      break;
    }
  }
  CHECK(row > first);
  if (row < 0) return;
  ui.pause();
  const std::string before = ui.app.inspector_fields()[size_t(row)].value();
  ui.click(ui.app.inspector_row_rect(row));
  CHECK(ui.app.inspector_selection() == row);
  CHECK(ui.app.inspector_fields()[size_t(row)].value() == before);  // only selected
  ui.pause();
  ui.click(ui.app.inspector_row_rect(row));
  CHECK(ui.app.inspector_fields()[size_t(row)].value() != before);  // and now stepped
  ui.tap(twill::kLeft);
  CHECK(ui.app.inspector_fields()[size_t(row)].value() == before);
  // Dragged to the right across the row: stepped on, a step every few pixels.
  const twill::Rect rr = ui.app.inspector_row_rect(row);
  ui.pause();
  ui.drag(rr.x + rr.w / 2, rr.y + rr.h / 2, rr.x + rr.w / 2 + 200, rr.y + rr.h / 2);
  CHECK(ui.app.inspector_fields()[size_t(row)].value() != before);
  ui.tap(twill::kB);
  CHECK(!ui.app.inspector_open());

  // The wheel, and putting the panel away.
  ui.tap(twill::kX);
  CHECK(ui.app.inspector_open());
  const int sel = ui.app.inspector_selection();
  const twill::Rect panel = ui.app.inspector_rect();
  ui.wheel(panel.x + panel.w / 2, panel.y + panel.h / 2, -1);
  CHECK(ui.app.inspector_selection() != sel);
  ui.wheel(panel.x + panel.w / 2, panel.y + panel.h / 2, 1);
  CHECK(ui.app.inspector_selection() == sel);
  ui.pause();
  ui.click(panel, 2);
  CHECK(!ui.app.inspector_open());
  ui.tap(twill::kX);
  ui.pause();
  ui.click(panel.x > 20 ? 5 : panel.right() + 5, panel.y + panel.h / 2);
  CHECK(!ui.app.inspector_open());
}

// A row that opens another panel, double-clicked: the second click isn't for the new panel's row.
void test_ui_pointer_double_click_opens_once() {
  UiDriver ui;
  ui.app.open_main_menu();
  ui.step(0);
  CHECK(ui.app.inspector_open());
  int row = -1;
  for (int i = 0; i < int(ui.app.inspector_fields().size()); ++i)
    if (ui.app.inspector_fields()[size_t(i)].label == "Controls") row = i;
  CHECK(row >= 0);
  if (row < 0) return;
  ui.app.select_inspector_row(row);
  ui.step(0);
  const twill::Rect r = ui.app.inspector_row_rect(row);
  CHECK(!r.empty());
  ui.click(r);  // the selected row: its job, the controls panel
  const std::string title = ui.app.inspector_title();
  CHECK(title != twill::App::kMainMenuTitle);
  const int sel = ui.app.inspector_selection();
  ui.click(r);  // the double click's second
  CHECK(ui.app.inspector_open() && ui.app.inspector_title() == title && ui.app.inspector_selection() == sel);
}

// The pointer in the piano roll: a click on an empty cell adds a note at once, a drag from its end
// changes its length, a drag of the note moves it, a double click deletes it; a click and drag on
// empty cells draws a note's length; Shift + a drag over empty cells selects; a right-click
// deletes; the wheel scrolls; the lane strip takes a velocity.
void test_ui_pointer_roll() {
  using twill::Tick;
  UiDriver ui;
  ui.tap(twill::kRight, twill::kSelect);  // the roll, on Kick
  ui.step(0);                             // Select let go of: the roll scrolls to the clip's notes
  CHECK(ui.app.view() == twill::App::View::PianoRoll);
  twill::PianoRollView& roll = ui.app.roll();
  const size_t before = ui.clip().notes.size();
  const twill::Note first = ui.clip().notes.front();
  const Tick s = roll.grid_ticks();
  const int p = first.pitch + 1;
  for (const twill::Note& n : ui.clip().notes) CHECK(n.pitch != p);
  auto find = [&](Tick start, int pitch) -> const twill::Note* {
    for (const twill::Note& n : ui.clip().notes)
      if (n.start == start && n.pitch == pitch) return &n;
    return nullptr;
  };
  auto mid = [](const twill::Rect& r, int& x, int& y) {
    x = r.x + r.w / 2;
    y = r.y + r.h / 2;
  };

  // A click: a note, selected.
  ui.click(roll.cell_rect(2 * s, p));
  CHECK(ui.clip().notes.size() == before + 1);
  const twill::Note* n = find(2 * s, p);
  CHECK(n && roll.selection().size() == 1 && roll.selection()[0] == n->id);
  if (!n) return;
  const Tick len = n->length;
  // Its right end dragged two cells on: two steps longer.
  ui.pause();
  const twill::Rect end_cell = roll.cell_rect(2 * s + len, p);
  ui.drag(end_cell.x - 1, end_cell.y + end_cell.h / 2, end_cell.x - 1 + 2 * end_cell.w, end_cell.y + end_cell.h / 2);
  n = find(2 * s, p);
  CHECK(n && n->length == len + 2 * s);
  // The note dragged a cell on and a row up.
  ui.pause();
  int x, y;
  mid(roll.cell_rect(2 * s, p), x, y);
  const twill::Rect c0 = roll.cell_rect(2 * s, p);
  ui.drag(x, y, x + c0.w, y - c0.h);
  CHECK(!find(2 * s, p));
  n = find(3 * s, p + 1);
  CHECK(n != nullptr);
  CHECK(ui.clip().notes.size() == before + 1);
  // A double click on it: deleted.
  ui.pause();
  mid(roll.cell_rect(3 * s, p + 1), x, y);
  ui.click(x, y);
  ui.click(x, y);
  CHECK(!find(3 * s, p + 1));
  CHECK(ui.clip().notes.size() == before);

  // Pressed on an empty cell and dragged on: a note as long as the drag.
  ui.pause();
  mid(roll.cell_rect(4 * s, p), x, y);
  ui.drag(x, y, x + 3 * c0.w, y);
  n = find(4 * s, p);
  CHECK(n && n->length > s);
  ui.tap(twill::kB, twill::kSelect);  // undone in one step
  CHECK(!find(4 * s, p));
  CHECK(ui.clip().notes.size() == before);

  // Shift + a drag over empty cells, across the first note's row: it's selected, and no note added.
  ui.pause();
  const twill::Rect a = roll.cell_rect(first.start, first.pitch + 2);
  const twill::Rect b = roll.cell_rect(first.start + s, first.pitch - 1);
  CHECK(!a.empty() && !b.empty());
  ui.drag(a.x + a.w / 2, a.y + a.h / 2, b.x + b.w / 2, b.y + b.h / 2, 8, false, true);
  CHECK(ui.clip().notes.size() == before);
  bool selected = false;
  for (uint32_t id : roll.selection()) selected = selected || id == first.id;
  CHECK(selected);
  // A right-click on it: deleted (with whatever else the area selected).
  ui.pause();
  mid(roll.cell_rect(first.start, first.pitch), x, y);
  ui.click(x, y, 2);
  CHECK(!find(first.start, first.pitch));
  ui.tap(twill::kB, twill::kSelect);
  CHECK(find(first.start, first.pitch) != nullptr);

  // The lane strip (velocity): pressed low under the first note, it's quieter.
  const twill::Rect lane = roll.lane_rect();
  CHECK(!lane.empty());
  if (!lane.empty()) {
    ui.pause();
    const twill::Rect col = roll.cell_rect(first.start, first.pitch);
    ui.click(col.x + col.w / 2, lane.bottom() - lane.h / 5);
    const twill::Note* f = find(first.start, first.pitch);
    CHECK_MSG(f && f->velocity < 50, "velocity %d", f ? int(f->velocity) : -1);
  }

  // A key: the cursor to its row (and its note heard). The ruler: the cursor to that step.
  {
    ui.pause();
    const twill::Rect keys = roll.keys_rect();
    const twill::Rect row = roll.cell_rect(first.start, first.pitch + 3);
    ui.pointer(twill::PointerEvent::Down, keys.x + keys.w / 2, row.y + row.h / 2);
    ui.step(0);
    CHECK_MSG(roll.cursor_pitch() == first.pitch + 3, "cursor pitch %d", roll.cursor_pitch());
    CHECK(roll.key_held() == first.pitch + 3);  // sounding while held
    ui.pointer(twill::PointerEvent::Up, keys.x + keys.w / 2, row.y + row.h / 2);
    ui.step(0);
    CHECK(roll.key_held() < 0);
    ui.pause();
    const twill::Rect ruler = roll.ruler_rect();
    const twill::Rect col = roll.cell_rect(5 * s, first.pitch);
    ui.click(col.x + col.w / 2, ruler.y + ruler.h / 2);
    CHECK_MSG(roll.cursor() == 5 * s, "cursor %d", int(roll.cursor()));
    CHECK(!ui.app.engine().playing());  // stopped: only the cursor
    // Playing: playback goes there too.
    ui.audio = true;
    ui.tap(twill::kStart);
    ui.step(0);
    CHECK(ui.app.engine().playing());
    ui.pause();
    const twill::Rect col2 = roll.cell_rect(12 * s, first.pitch);
    ui.click(col2.x + col2.w / 2, ruler.y + ruler.h / 2);
    ui.step(0);
    const Tick pos = ui.app.engine().position();
    CHECK_MSG(pos >= 12 * s && pos < 14 * s, "playing from %d", int(pos));
    ui.tap(twill::kStart);
    ui.audio = false;
  }

  // The wheel: rows scroll; Shift + wheel... (time) is covered by the gestures.
  const int top = roll.top_row();
  const twill::Rect grid_cell = roll.cell_rect(first.start, first.pitch);
  ui.wheel(grid_cell.x, grid_cell.y, -2);
  CHECK(roll.top_row() > top);
  ui.wheel(grid_cell.x, grid_cell.y, 2);
  CHECK(roll.top_row() == top);
}

// A finger in the piano roll: a tap adds a note when it's let go of; a drag over empty cells
// scrolls and adds nothing; a long press, then a drag, selects.
void test_ui_touch_roll() {
  using twill::PointerEvent;
  using twill::Tick;
  UiDriver ui;
  ui.tap(twill::kRight, twill::kSelect);
  ui.step(0);
  twill::PianoRollView& roll = ui.app.roll();
  const size_t before = ui.clip().notes.size();
  const twill::Note first = ui.clip().notes.front();
  const Tick s = roll.grid_ticks();
  const twill::Rect c = roll.cell_rect(2 * s, first.pitch + 1);
  const int x = c.x + c.w / 2, y = c.y + c.h / 2;
  ui.pointer(PointerEvent::Down, x, y, 1, true);
  ui.step(0);
  CHECK(ui.clip().notes.size() == before);  // not yet: it may be a scroll
  ui.pointer(PointerEvent::Up, x, y, 1, true);
  ui.step(0);
  CHECK(ui.clip().notes.size() == before + 1);
  ui.tap(twill::kB, twill::kSelect);
  CHECK(ui.clip().notes.size() == before);

  ui.pause();
  const int top = roll.top_row();
  const twill::Rect e = roll.cell_rect(6 * s, first.pitch + 3);
  ui.drag(e.x + e.w / 2, e.y + e.h / 2, e.x + e.w / 2, e.y + e.h / 2 + 6 * e.h, 8, true);
  CHECK(roll.top_row() < top);  // dragged down: the rows above come into view
  CHECK(ui.clip().notes.size() == before);

  // A long press on an empty cell, then a drag down over the first note: selected.
  ui.pause();
  const twill::Rect a = roll.cell_rect(first.start, first.pitch + 2);
  const twill::Rect b = roll.cell_rect(first.start, first.pitch - 1);
  CHECK(!a.empty() && !b.empty());
  ui.pointer(PointerEvent::Down, a.x + a.w / 2, a.y + a.h / 2, 1, true);
  ui.step(0);
  ui.platform.advance_ms(600);
  ui.step(0);
  for (int i = 1; i <= 6; ++i) {
    ui.pointer(PointerEvent::Move, a.x + a.w / 2, a.y + a.h / 2 + (b.y - a.y) * i / 6, 1, true);
    ui.step(0);
  }
  ui.pointer(PointerEvent::Up, b.x + b.w / 2, b.y + b.h / 2, 1, true);
  ui.step(0);
  bool selected = false;
  for (uint32_t id : roll.selection()) selected = selected || id == first.id;
  CHECK(selected);
  CHECK(ui.clip().notes.size() == before);
}

void test_ui_two_fingers_pan_and_pinch() {
  using twill::PointerEvent;
  UiDriver ui;
  auto fingers = [&](int ax0, int bx0, int ax1, int bx1, int y0, int y1) {
    ui.pause();
    ui.pointer(PointerEvent::Down, ax0, y0, 1, true, 1);
    ui.step(0);
    ui.pointer(PointerEvent::Down, bx0, y0, 1, true, 2);
    ui.step(0);
    for (int i = 1; i <= 10; ++i) {
      ui.pointer(PointerEvent::Move, ax0 + (ax1 - ax0) * i / 10, y0 + (y1 - y0) * i / 10, 1, true, 1);
      ui.pointer(PointerEvent::Move, bx0 + (bx1 - bx0) * i / 10, y0 + (y1 - y0) * i / 10, 1, true, 2);
      ui.step(0);
    }
    ui.pointer(PointerEvent::Up, ax1, y1, 1, true, 1);
    ui.pointer(PointerEvent::Up, bx1, y1, 1, true, 2);
    ui.step(0);
  };
  twill::ArrangementView& arr = ui.app.arrangement();
  fingers(700, 900, 400, 600, 300, 300);
  CHECK(arr.scroll_bar() > 0);
  CHECK(arr.bars_per_cell() == 1);
  fingers(300, 900, 550, 650, 300, 300);
  CHECK(arr.bars_per_cell() > 1);
  fingers(550, 650, 300, 900, 300, 300);
  CHECK(arr.bars_per_cell() == 1);
  CHECK(ui.app.project() == ui_test_song::make());

  ui.app.show(twill::App::View::PianoRoll);
  ui.step(0);
  twill::PianoRollView& roll = ui.app.roll();
  const int row = roll.top_row();
  fingers(400, 600, 400, 600, 300, 500);
  CHECK(roll.top_row() < row);
  const twill::Tick grid = roll.grid_ticks();
  fingers(300, 900, 550, 650, 300, 300);
  CHECK(roll.grid_ticks() > grid);
}

void test_ui_touch_held_press_is_let_go() {
  using twill::PointerEvent;
  UiDriver ui;
  ui.tap(twill::kRight, twill::kSelect);
  ui.step(0);
  const twill::Rect keys = ui.app.roll().keys_rect();
  const twill::Note first = ui.clip().notes.front();
  const twill::Rect row = ui.app.roll().cell_rect(first.start, first.pitch);
  const int x = keys.x + keys.w / 2, y = row.y + row.h / 2;

  ui.pointer(PointerEvent::Down, x, y, 1, true);
  ui.step(0);
  CHECK(ui.app.roll().key_held() == first.pitch);
  ui.platform.advance_ms(600);
  ui.step(0);
  CHECK(ui.app.roll().key_held() == first.pitch);
  ui.pointer(PointerEvent::Up, x, y, 1, true);
  ui.step(0);
  CHECK(ui.app.roll().key_held() == -1);

  for (const int held_ms : {0, 600}) {
    ui.pause();
    ui.pointer(PointerEvent::Down, x, y, 1, true, 1);
    ui.step(0);
    ui.platform.advance_ms(held_ms);
    ui.step(0);
    CHECK(ui.app.roll().key_held() == first.pitch);
    ui.pointer(PointerEvent::Down, x + 300, y, 1, true, 2);
    ui.step(0);
    CHECK_MSG(ui.app.roll().key_held() == -1, "still held by a second finger after %d ms", held_ms);
    ui.pointer(PointerEvent::Up, x, y, 1, true, 1);
    ui.pointer(PointerEvent::Up, x + 300, y, 1, true, 2);
    ui.step(0);
  }

  ui.pause();
  ui.pointer(PointerEvent::Down, x, y, 1, true);
  ui.step(0);
  CHECK(ui.app.roll().key_held() == first.pitch);
  ui.pointer(PointerEvent::Cancel, x, y, 1, true);
  ui.step(0);
  CHECK(ui.app.roll().key_held() == -1);
}

void test_ui_touch_new_press_survives_the_old_one_ending() {
  using twill::PointerEvent;
  UiDriver ui;
  ui.tap(twill::kRight, twill::kSelect);
  ui.step(0);
  const twill::Rect keys = ui.app.roll().keys_rect();
  const twill::Note first = ui.clip().notes.front();
  const twill::Rect row = ui.app.roll().cell_rect(first.start, first.pitch);
  const int x = keys.x + keys.w / 2, y = row.y + row.h / 2;
  ui.pointer(PointerEvent::Down, x, y, 1, true, 1);
  ui.step(0);
  CHECK(ui.app.roll().key_held() == first.pitch);
  ui.pointer(PointerEvent::Cancel, x, y, 1, true, 1);
  ui.pointer(PointerEvent::Down, x, y, 1, true, 2);
  ui.step(0);
  CHECK(ui.app.roll().key_held() == first.pitch);
  ui.pointer(PointerEvent::Up, x, y, 1, true, 2);
  ui.step(0);
  CHECK(ui.app.roll().key_held() == -1);
}

void test_ui_touch_key_is_let_go_behind_whatever_opened() {
  using twill::PointerEvent;
  const std::function<void(UiDriver&)> openers[] = {
      [](UiDriver& ui) { ui.app.open_main_menu(); },
      [](UiDriver& ui) { ui.app.show_notice("Loaded", "A preset"); },
      [](UiDriver& ui) { ui.app.save_sound_preset(0); },
      [](UiDriver& ui) { ui.app.ask_render(false); },
      [](UiDriver& ui) {
        ui.platform.menu_is_for_quitting = true;
        ui.tap(twill::kMenu);
        CHECK(ui.app.quit_menu_open());
      },
      [](UiDriver& ui) {
        ui.app.open_benchmark();
        CHECK(ui.go_to_row("Live playback stress"));
        ui.tap(twill::kA);
        CHECK(ui.app.benchmarking());
      },
  };
  for (const bool slide : {false, true}) {
    for (const auto& open : openers) {
      UiDriver ui;
      ui.tap(twill::kRight, twill::kSelect);
      ui.step(0);
      const twill::Rect keys = ui.app.roll().keys_rect();
      const int x = keys.x + keys.w / 2, y = keys.y + keys.h / 2;
      ui.pointer(PointerEvent::Down, x, y, 1, true);
      ui.step(0);
      if (slide) ui.pointer(PointerEvent::Move, x, y + 60, 1, true);
      ui.step(0);
      CHECK(ui.app.roll().key_held() >= 0);
      open(ui);
      ui.step(0);
      ui.pointer(PointerEvent::Up, x, slide ? y + 60 : y, 1, true);
      ui.step(0);
      CHECK(ui.app.roll().key_held() == -1);
    }
  }
}

void test_ui_touch_tap_needs_its_own_press() {
  using twill::PointerEvent;
  using V = twill::App::View;
  {
    UiDriver ui;
    ui.app.show(V::PianoRoll);
    ui.step(0);
    const size_t notes = ui.clip().notes.size();
    const twill::Rect cell = ui.app.roll().cell_rect(3 * ui.app.roll().grid_ticks(), ui.clip().notes.front().pitch + 2);
    const int x = cell.x + cell.w / 2, y = cell.y + cell.h / 2;
    ui.pointer(PointerEvent::Down, x, y, 1, true, 1);
    ui.pointer(PointerEvent::Down, x + 200, y, 1, true, 2);
    ui.step(0);
    ui.pointer(PointerEvent::Up, x, y, 1, true, 1);
    ui.pointer(PointerEvent::Up, x + 200, y, 1, true, 2);
    ui.step(0);
    auto tap = [&](const twill::Rect& r) {
      ui.pointer(PointerEvent::Down, r.x + r.w / 2, r.y + r.h / 2, 1, true);
      ui.step(0);
      ui.pointer(PointerEvent::Up, r.x + r.w / 2, r.y + r.h / 2, 1, true);
      ui.step(0);
    };
    ui.pause();
    tap(ui.app.tab_rect(V::Arrangement));
    CHECK(ui.app.view() == V::Arrangement);
    ui.pause();
    const twill::Rect clip = ui.app.arrangement().bar_rect(0, 1);
    tap(clip);
    tap(clip);
    CHECK(ui.app.view() == V::PianoRoll);
    CHECK(ui.clip().notes.size() == notes);
  }
  {
    UiDriver ui;
    ui.app.show(V::Instrument);
    ui.step(0);
    const int row = ui.app.instrument().find_row("Timbre");
    const twill::Rect r = ui.app.instrument().row_rect(row);
    const int x = r.x + 10, y = r.y + r.h / 2;
    ui.click(x, y);
    CHECK(ui.app.instrument().selection() == row);
    ui.pause();
    ui.pointer(PointerEvent::Down, x, y, 1, true, 1);
    ui.pointer(PointerEvent::Down, x + 100, y, 1, true, 2);
    ui.step(0);
    ui.pointer(PointerEvent::Up, x, y, 1, true, 1);
    ui.pointer(PointerEvent::Up, x + 100, y, 1, true, 2);
    ui.step(0);
    const float timbre = ui.app.project().tracks[0].macro.timbre;
    ui.app.open_main_menu();
    ui.step(0);
    ui.pause();
    ui.pointer(PointerEvent::Down, x, y, 1, true);
    ui.step(0);
    CHECK(!ui.app.inspector_open());
    ui.pointer(PointerEvent::Up, x, y, 1, true);
    ui.step(0);
    CHECK(ui.app.project().tracks[0].macro.timbre == timbre);
  }
  {
    UiDriver ui;
    ui.app.open_main_menu();
    ui.step(0);
    const twill::Rect r = ui.app.inspector_row_rect(ui.app.inspector_selection());
    const int x = r.x + r.w / 2, y = r.y + r.h / 2;
    ui.pointer(PointerEvent::Down, x, y, 1, true, 1);
    ui.pointer(PointerEvent::Down, x, y + 60, 1, true, 2);
    ui.step(0);
    ui.pointer(PointerEvent::Up, x, y, 1, true, 1);
    ui.pointer(PointerEvent::Up, x, y + 60, 1, true, 2);
    ui.step(0);
    ui.app.close_inspector();
    ui.pause();
    ui.pointer(PointerEvent::Down, x, y, 1, true);
    ui.step(0);
    ui.app.open_main_menu();
    ui.step(0);
    const std::string title = ui.app.inspector_title();
    const auto project = ui.app.project();
    ui.pointer(PointerEvent::Up, x, y, 1, true);
    ui.step(0);
    CHECK(ui.app.inspector_open() && ui.app.inspector_title() == title);
    CHECK(ui.app.project() == project);
    CHECK(!ui.app.notice_open() && !ui.app.render_dialog_open());
  }
}

void test_ui_touch_edits_stay_separate_undo_steps() {
  using twill::PointerEvent;
  UiDriver ui;
  ui.app.show(twill::App::View::Mixer);
  ui.step(0);
  const twill::Project& p = ui.app.project();
  const twill::Rect kick = ui.app.mixer().cell_rect(0, twill::MixerView::kLevelRow);
  const twill::Rect mute = ui.app.mixer().cell_rect(1, twill::MixerView::kMuteRow);
  const int x = kick.x + kick.w / 2, bottom = kick.bottom() - 1;

  ui.pointer(PointerEvent::Down, x, bottom, 1, true);
  ui.step(0);
  ui.platform.advance_ms(600);
  ui.step(0);
  ui.pointer(PointerEvent::Up, x, bottom, 1, true);
  ui.step(0);
  CHECK(p.tracks[0].level == 0);
  ui.pause();
  ui.pointer(PointerEvent::Down, mute.x + mute.w / 2, mute.y + mute.h / 2, 1, true);
  ui.pointer(PointerEvent::Up, mute.x + mute.w / 2, mute.y + mute.h / 2, 1, true);
  ui.step(0);
  CHECK(p.tracks[1].mute);
  ui.app.history().undo();
  CHECK(!p.tracks[1].mute && p.tracks[0].level == 0);

  ui.pause();
  ui.pointer(PointerEvent::Down, x, kick.y, 1, true);
  ui.step(0);
  CHECK(p.tracks[0].level > 0.99f);
  ui.tap(twill::kRight, twill::kSelect);
  CHECK(ui.app.view() != twill::App::View::Mixer);
  ui.pointer(PointerEvent::Up, x, kick.y, 1, true);
  ui.step(0);
  ui.app.show(twill::App::View::Mixer);
  ui.pause();
  ui.pointer(PointerEvent::Down, mute.x + mute.w / 2, mute.y + mute.h / 2, 1, true);
  ui.pointer(PointerEvent::Up, mute.x + mute.w / 2, mute.y + mute.h / 2, 1, true);
  ui.step(0);
  CHECK(p.tracks[1].mute);
  ui.app.history().undo();
  CHECK(!p.tracks[1].mute && p.tracks[0].level > 0.99f);
}

void test_ui_pointer_arrangement() {
  using twill::PointerEvent;
  using twill::Tick;
  const Tick bar = 4 * twill::kTicksPerQuarter;
  UiDriver ui;
  CHECK(ui.app.view() == twill::App::View::Arrangement);
  twill::ArrangementView& arr = ui.app.arrangement();
  auto snare = [&]() -> const std::vector<twill::Placement>& { return ui.app.project().tracks[1].arrangement; };
  auto find = [&](Tick start) {
    for (const twill::Placement& pl : snare())
      if (pl.start == start) return &pl;
    return static_cast<const twill::Placement*>(nullptr);
  };
  CHECK(snare().size() == 1 && snare()[0].start == 2 * bar);
  ui.tap(twill::kLeft, twill::kL);  // zoomed out: twelve bars in view
  CHECK(arr.bars_per_cell() == 2);

  // A click on an empty bar: a one-bar clip there, at once, on that track.
  ui.click(arr.bar_rect(1, 0));
  CHECK(ui.app.track() == 1);
  CHECK(snare().size() == 2 && find(0) && find(0)->length == bar);

  // A drag from an empty bar: the new clip as long as it went.
  ui.pause();
  const twill::Rect b9 = arr.bar_rect(1, 9), b11 = arr.bar_rect(1, 11);
  CHECK(!b9.empty() && !b11.empty());
  ui.drag(b9.x + b9.w / 2, b9.y + b9.h / 2, b11.x + b11.w / 2, b11.y + b11.h / 2);
  CHECK(find(9 * bar) && find(9 * bar)->length == 3 * bar);
  ui.app.history().undo();  // one step for the new clip and its length
  CHECK(!find(9 * bar));

  // A clip dragged a bar back, then its end a bar on.
  ui.pause();
  const twill::Rect b3 = arr.bar_rect(1, 3), b2 = arr.bar_rect(1, 2);
  ui.drag(b3.x + b3.w / 2, b3.y + b3.h / 2, b2.x + b2.w / 2, b2.y + b2.h / 2);
  CHECK(find(bar) && find(bar)->length == 6 * bar && !find(2 * bar));
  ui.pause();
  const twill::Rect b7 = arr.bar_rect(1, 7);
  ui.drag(b7.x - 2, b7.y + b7.h / 2, b7.x - 2 + b7.w, b7.y + b7.h / 2);
  CHECK(find(bar) && find(bar)->length == 7 * bar);
  // Into the clip at bar 0: no room, so it stays.
  ui.pause();
  ui.drag(b3.x + b3.w / 2, b3.y + b3.h / 2, b2.x + b2.w / 2 - b2.w, b2.y + b2.h / 2);
  CHECK(find(bar) && find(0));

  // A double click on a clip: open in the roll.
  ui.pause();
  ui.click(b3);
  ui.click(b3);
  CHECK(ui.app.view() == twill::App::View::PianoRoll);
  CHECK(ui.app.open_placement() && ui.app.open_placement()->start == bar);
  ui.app.show(twill::App::View::Arrangement);
  ui.step(0);

  // A right-click on a clip: its menu, which deletes it.
  ui.pause();
  ui.click(b3, 2);
  CHECK(ui.app.inspector_open());
  CHECK(ui.go_to_row("Delete"));
  ui.tap(twill::kA);
  CHECK(!ui.app.inspector_open());
  CHECK(!find(bar) && snare().size() == 1);

  // The header: selects the track; a right-click, its settings.
  ui.pause();
  ui.click(arr.header_rect(3));
  CHECK(ui.app.track() == 3 && arr.cursor_bar() == -1 && !ui.app.inspector_open());
  ui.pause();
  ui.click(arr.header_rect(3), 2);
  CHECK(ui.app.inspector_open() && ui.app.inspector_title() == ui.app.project().tracks[3].name);
  ui.click(0, ui.canvas.height() - 1);  // off the panel: put away
  CHECK(!ui.app.inspector_open());

  // The ruler: the cursor to that bar.
  ui.pause();
  const twill::Rect r = arr.ruler_rect(), b5 = arr.bar_rect(3, 5);
  ui.click(b5.x + b5.w / 2, r.y + r.h / 2);
  CHECK(arr.cursor_bar() == 5);

  // Shift + wheel: along the bars.
  twill::PointerEvent e;
  e.type = PointerEvent::Wheel;
  e.x = b5.x;
  e.y = b5.y;
  e.wheel_y = -2;
  e.shift = true;
  ui.platform.pointer.push_back(e);
  ui.step(0);
  CHECK(arr.scroll_bar() == 4);
}

void test_ui_touch_arrangement() {
  using twill::PointerEvent;
  using twill::Tick;
  const Tick bar = 4 * twill::kTicksPerQuarter;
  UiDriver ui;
  twill::ArrangementView& arr = ui.app.arrangement();
  auto snare = [&]() -> const std::vector<twill::Placement>& { return ui.app.project().tracks[1].arrangement; };
  ui.tap(twill::kLeft, twill::kL);  // zoomed out: twelve bars in view
  // A tap on an empty bar: a clip, on the tap (the press might have been a scroll).
  const twill::Rect b0 = arr.bar_rect(1, 0);
  ui.pointer(PointerEvent::Down, b0.x + b0.w / 2, b0.y + b0.h / 2, 1, true);
  ui.step(0);
  CHECK(snare().size() == 1);
  ui.pointer(PointerEvent::Up, b0.x + b0.w / 2, b0.y + b0.h / 2, 1, true);
  ui.step(0);
  CHECK(snare().size() == 2 && snare()[0].start == 0);

  // A drag over empty bars: a scroll, and no clip.
  ui.pause();
  const twill::Rect b11 = arr.bar_rect(0, 11), b8 = arr.bar_rect(0, 8);
  CHECK(!b11.empty() && !b8.empty());
  ui.drag(b11.x + b11.w / 2, b11.y + b11.h / 2, b8.x + b8.w / 2, b8.y + b8.h / 2, 8, true);
  CHECK(arr.scroll_bar() == 3);
  CHECK(ui.app.project().tracks[0].arrangement.size() == 1);

  // A long press on a clip: its menu.
  ui.pause();
  const twill::Rect c = arr.bar_rect(1, 4);
  CHECK(!c.empty());
  ui.pointer(PointerEvent::Down, c.x + c.w / 2, c.y + c.h / 2, 1, true);
  ui.step(0);
  ui.platform.advance_ms(600);
  ui.step(0);
  CHECK(ui.app.inspector_open());
  CHECK(ui.go_to_row("Delete"));
  ui.pointer(PointerEvent::Up, c.x + c.w / 2, c.y + c.h / 2, 1, true);
  ui.step(0);
  CHECK(ui.app.inspector_open());  // letting go of the long press does nothing more
  (void)bar;
}

void test_ui_pointer_mixer() {
  UiDriver ui;
  ui.app.show(twill::App::View::Mixer);
  ui.step(0);
  twill::MixerView& mx = ui.app.mixer();
  const twill::Project& p = ui.app.project();
  // Kick's level: a press at the foot of its bar, then a drag to the top.
  const twill::Rect lv = mx.cell_rect(0, twill::MixerView::kLevelRow);
  ui.click(lv.x + lv.w / 2, lv.bottom() - 1);
  CHECK(p.tracks[0].level == 0);
  CHECK(mx.strip() == 0 && mx.row() == twill::MixerView::kLevelRow);
  ui.pause();
  ui.drag(lv.x + lv.w / 2, lv.bottom() - 1, lv.x + lv.w / 2, lv.y);
  CHECK(p.tracks[0].level > 0.99f);
  ui.app.history().undo();  // the drag is one step
  CHECK(p.tracks[0].level == 0);
  // A double click: its default.
  ui.pause();
  ui.click(lv);
  ui.click(lv);
  CHECK(std::fabs(p.tracks[0].level - 0.8f) < 1e-4f);

  // Snare's pan: the left end; a right-click, the middle.
  ui.pause();
  const twill::Rect pan = mx.cell_rect(1, twill::MixerView::kPanRow);
  ui.click(pan.x, pan.y + pan.h / 2);
  CHECK(p.tracks[1].pan == -1);
  CHECK(ui.app.track() == 1);
  ui.pause();
  ui.click(pan, 2);
  CHECK(p.tracks[1].pan == 0);
  ui.wheel(pan.x + pan.w / 2, pan.y + pan.h / 2, 2);
  CHECK(std::fabs(p.tracks[1].pan - 0.08f) < 1e-4f);

  // M switches on the press.
  ui.pause();
  const twill::Rect m = mx.cell_rect(2, twill::MixerView::kMuteRow);
  ui.click(m);
  CHECK(p.tracks[2].mute);
  ui.pause();
  ui.click(m);
  CHECK(!p.tracks[2].mute);
}

void test_ui_pointer_sound() {
  UiDriver ui;
  ui.app.show(twill::App::View::Instrument);
  ui.step(0);
  twill::InstrumentView& iv = ui.app.instrument();
  const twill::Project& p = ui.app.project();
  const int r = iv.find_row("Timbre");
  CHECK(r > 0);
  const twill::Rect bar = iv.value_bar_rect(r), row = iv.row_rect(r);
  CHECK(!bar.empty());
  // A press on its bar: selected and set there; a drag goes on setting it, as one undo step.
  ui.click(bar.x, bar.y);
  CHECK(iv.selection() == r);
  CHECK(p.tracks[0].macro.timbre == 0);
  ui.pause();
  ui.drag(bar.x, bar.y, bar.right() + 20, bar.y);
  CHECK(p.tracks[0].macro.timbre == 1);
  ui.app.history().undo();
  CHECK(p.tracks[0].macro.timbre == 0);
  // A right-click: its default.
  ui.pause();
  ui.click(row, 2);
  CHECK(p.tracks[0].macro.timbre == 0.5f);
  // A click on the selected row, off the bar: a step.
  ui.pause();
  ui.click(row.x + 10, row.y + row.h / 2);
  CHECK(p.tracks[0].macro.timbre > 0.5f);
  // The wheel off the bars: through the list.
  ui.wheel(row.x + 10, row.y + row.h / 2, -1);
  CHECK(iv.selection() == r + 1);

  // A drag across the engine's row: three engines on, to the sampler.
  ui.pause();
  const twill::Rect er = iv.row_rect(0);
  const int step = int(ui.app.u(12));
  ui.drag(er.x + 10, er.y + er.h / 2, er.x + 10 + 3 * step + step / 2, er.y + er.h / 2);
  CHECK(p.tracks[0].instrument == twill::InstrumentType::Sampler);

  // The sample's row: selected, then opened (the browser); in it, Factory/ opened, then the first
  // sample picked.
  const int sr = iv.find_row("Sample");
  CHECK(sr > 0);
  ui.pause();
  ui.click(iv.row_rect(sr));
  CHECK(iv.selection() == sr && !iv.browsing());
  ui.pause();
  ui.click(iv.row_rect(sr));
  CHECK(iv.browsing());
  CHECK(iv.browser_selection() == 1);  // Factory/
  ui.pause();
  ui.click(iv.entry_rect(1));
  CHECK(iv.browsing() && iv.browser_selection() == 1);  // in Factory/: 36 Kick.wav
  ui.pause();
  ui.click(iv.entry_rect(1));
  CHECK(!iv.browsing());
  CHECK(p.tracks[0].sampler.sample == "samples/Factory/36 Kick.wav");
  // Opened again and put away with a right-click.
  ui.pause();
  ui.click(iv.row_rect(sr));
  CHECK(iv.browsing());
  ui.pause();
  ui.click(iv.entry_rect(1), 2);
  CHECK(!iv.browsing());
}

// The recorder on its own: waiting for a sound keeps a moment from before it; the take is trimmed
// to just before the sound and to where it dies away, normalized, and saved as a WAV.
// Stereo: the first two channels kept apart, through the wait, the trim and the file.
void test_recorder_stereo() {
  twill::NullPlatform p;
  p.inputs = {"USB Synth"};
  p.capture_info = {48000, 2};
  twill::Recorder r(p);
  std::string err;
  CHECK(r.open("", err));
  r.channel = twill::Recorder::kStereo;
  r.normalize = false;
  for (int i = 0; i < 4800; ++i) p.capture_feed.insert(p.capture_feed.end(), {0.0f, 0.0f});
  r.tick();
  r.start(true);
  CHECK(r.state() == twill::Recorder::State::Listening && r.take_channels() == 2);
  // Left loud, right half as loud and the other way up: a decaying tone.
  for (int i = 0; i < 24000; ++i) {
    const float x = 0.5f * std::exp(-float(i) / 4800) * std::sin(float(i) * 0.06f);
    p.capture_feed.insert(p.capture_feed.end(), {x, -0.5f * x});
  }
  for (int i = 0; i < 4800; ++i) p.capture_feed.insert(p.capture_feed.end(), {0.0f, 0.0f});
  r.tick();
  CHECK(r.state() == twill::Recorder::State::Recording);
  r.stop();
  CHECK(r.state() == twill::Recorder::State::Review);
  CHECK(r.take().size() == r.take_frames() * 2);
  CHECK(r.keep_end() > r.keep_start() && r.keep_end() <= r.take_frames());
  const std::vector<float> out = r.result();
  CHECK(out.size() == (r.keep_end() - r.keep_start()) * 2);
  bool apart = true;
  for (size_t i = 0; i + 1 < out.size(); i += 2) apart = apart && std::fabs(out[i + 1] + 0.5f * out[i]) < 1e-5f;
  CHECK(apart);
  const std::vector<uint8_t> wav = r.wav();
  CHECK(wav.size() > 44 && wav[22] == 2);  // two channels in the header
  // Mono from the same input: one channel.
  r.cancel();
  r.channel = 1;
  r.start(false);
  CHECK(r.take_channels() == 1);
}

// The output converted from the engine's 48 kHz to a device's 44.1 kHz: a tone keeps its pitch,
// its level, and a tone above the new Nyquist doesn't fold back down.
void test_sample_decode_limits() {
  const std::vector<float> signal(4800 * 2, 0.125f);
  const auto wav = twill::encode_wav16(signal.data(), 4800);
  std::string error;
  const auto decode = [&](twill::SampleDecodeLimits limits) {
    error.clear();
    return twill::decode_sample(wav.data(), wav.size(), "reference", error, limits);
  };
  CHECK(!decode({4096, 0}));
  CHECK(error.find("sample memory") != std::string::npos);
  CHECK(!decode({0, 25000}));
  CHECK(error.find("decode memory") != std::string::npos);
  CHECK(!decode({0, 250000, 250001}));
  CHECK(error.find("decode memory") != std::string::npos);
  const auto sample = decode({50000, 250000});
  CHECK(sample && sample->frames == 4800 && sample->channels == 2);
  CHECK(decode(twill::SampleDecodeLimits::from_free_memory(160000, 320000)) != nullptr);
  CHECK(!decode(twill::SampleDecodeLimits::from_free_memory(10000, 320000)));
  CHECK(error.find("decode memory") != std::string::npos);
}

void test_bounded_sample_loads() {
  struct LimitedPlatform : twill::NullPlatform {
    std::string too_large;
    size_t heap_available = 200000;
    size_t sample_decode_budget() const override { return heap_available; }
    FileRead read_file_result(const char* path, std::vector<uint8_t>& out) override {
      if (too_large == path) return FileRead::TooLarge;
      return NullPlatform::read_file_result(path, out);
    }
  };
  LimitedPlatform p;
  p.budget = 5000;
  const std::vector<float> signal(1000 * 2, 0.125f);
  const auto wav = twill::encode_wav16(signal.data(), 1000);
  for (const char* path : {"first.wav", "second.wav", "preview.wav"}) CHECK(p.write_file(path, wav));
  const std::string one = "<region> sample=first.wav\n";
  const std::string two = one + "<region> sample=second.wav\n";
  CHECK(p.write_file("one.sfz", {one.begin(), one.end()}));
  CHECK(p.write_file("two.sfz", {two.begin(), two.end()}));
  twill::App app(p);
  app.load_multisample("one.sfz");
  std::string error;
  CHECK(!app.load_sample("preview.wav", &error));
  CHECK(error.find("preset") != std::string::npos);
  app.finish_loading();
  CHECK(app.loaded_sample_bytes() == 4000);
  CHECK(!app.load_sample("preview.wav", &error));
  CHECK(error.find("sample memory") != std::string::npos);
  p.budget = 8500;
  CHECK(app.load_sample("preview.wav", &error) != nullptr);
  app.load_multisample("two.sfz");
  app.finish_loading();
  CHECK(!app.load_multisample("two.sfz", &error));
  CHECK(error.find("sample memory") != std::string::npos);
  CHECK(app.loaded_sample_bytes() == 8000);
  p.budget = 13000;
  app.retry_multisample("two.sfz");
  app.load_multisample("two.sfz");
  app.finish_loading();
  const auto* preset = app.load_multisample("two.sfz");
  CHECK(preset && preset->zones.size() == 2 && app.multisample_missing("two.sfz") == 0);

  p.budget = 20000;
  CHECK(p.write_file("oversized.wav", wav));
  const std::string oversized = one + "<region> sample=oversized.wav\n";
  CHECK(p.write_file("oversized.sfz", {oversized.begin(), oversized.end()}));
  p.too_large = "oversized.wav";
  app.load_multisample("oversized.sfz");
  app.finish_loading();
  CHECK(!app.load_multisample("oversized.sfz", &error));
  CHECK(error.find("read limit") != std::string::npos);
  CHECK(!app.load_sample("oversized.wav", &error));
  CHECK(error.find("read limit") != std::string::npos);
  p.too_large.clear();
  CHECK(app.load_sample("oversized.wav", &error) != nullptr);

  const std::string with_include = one + "#include \"oversized-zones.sfz\"\n";
  const std::string extra_zone = "<region> sample=second.wav\n";
  CHECK(p.write_file("with-include.sfz", {with_include.begin(), with_include.end()}));
  CHECK(p.write_file("oversized-zones.sfz", {extra_zone.begin(), extra_zone.end()}));
  p.too_large = "oversized-zones.sfz";
  app.load_multisample("with-include.sfz");
  app.finish_loading();
  CHECK(!app.load_multisample("with-include.sfz", &error));
  CHECK(error.find("read limit: oversized-zones.sfz") != std::string::npos);
  p.too_large.clear();
  app.retry_multisample("with-include.sfz");
  app.load_multisample("with-include.sfz");
  app.finish_loading();
  const auto* complete = app.load_multisample("with-include.sfz");
  CHECK(complete && complete->zones.size() == 2);

  const auto load = [&](const char* path) {
    twill::PresetLoader loader(p, false);
    twill::PresetLoader::Job job;
    job.path = path;
    loader.start(std::move(job));
    twill::PresetLoader::Result result;
    CHECK(loader.take(result));
    return result;
  };
  for (const auto* path : {"with-include.sfz", "oversized-zones.sfz", "first.wav"}) {
    p.too_large = path;
    const auto rejected = load("with-include.sfz");
    CHECK(!rejected.preset && rejected.capacity_error && rejected.samples.empty());
  }
  p.too_large.clear();
  const std::string text = one + "// " + std::string(4096, 'z') + "\n";
  CHECK(p.write_file("text-workspace.sfz", {text.begin(), text.end()}));
  p.heap_available = 3000;
  const auto rejected = load("text-workspace.sfz");
  CHECK(!rejected.preset && rejected.capacity_error);
  CHECK(rejected.error.find("read limit: text-workspace.sfz") != std::string::npos);
  p.heap_available = 200000;
  CHECK(load("text-workspace.sfz").preset != nullptr);
}

void test_sample_budget_project_switch() {
  struct LimitedPlatform : twill::NullPlatform {
    size_t sample_decode_budget() const override { return 200000; }
  } p;
  p.budget = 5000;
  const auto project = [](const char* path) {
    auto song = make_project(1, 4 * Q, 4 * Q);
    auto& track = song.tracks.front();
    track.instrument = twill::InstrumentType::Sampler;
    track.sampler.sample = path;
    std::vector<twill::Note>& notes = song.clips.front().notes;
    for (int i = 0; i < 8; ++i) {
      auto note = note_at(i * Q / 2);
      note.id = song.clips.front().next_note_id++;
      notes.push_back(note);
    }
    return song;
  };
  const std::vector<float> signal(1000 * 2, 0.5f);
  const auto wav = twill::encode_wav16(signal.data(), 1000);
  CHECK(p.write_file("old.wav", wav));
  CHECK(p.write_file("new.wav", wav));
  CHECK(p.write_file(twill::App::kAutosaveName, twill::save_project(project("old.wav"))));
  CHECK(p.write_file("projects/next.twill", twill::save_project(project("new.wav"))));
  twill::App app(p);
  CHECK(app.start());
  CHECK(app.loaded_sample_bytes() == 4000);
  CHECK(app.load_project_file("next"));
  twill::Canvas canvas;
  canvas.resize(1024, 768);
  twill::InputState start;
  start.held = twill::kStart;
  app.frame(start, canvas);
  bool sounded = false;
  float out[2 * 768];
  for (int frame = 0; frame < 135; ++frame) {
    app.engine().render(out, 768);
    if (frame == 0) CHECK(app.engine().playing());
    if (frame > 60) sounded |= std::any_of(out, out + 2 * 768, [](float v) { return std::fabs(v) > 0.0001f; });
    p.advance_ms(16);
    app.frame({}, canvas);
  }
  CHECK(sounded);
  CHECK(app.loaded_sample_bytes() == 4000);
  app.stop();
}

void test_resampler() {
  struct Tone {
    double phase = 0, hz = 1000;
    static void pull(void* u, float* buf, int n) {
      Tone* t = static_cast<Tone*>(u);
      for (int i = 0; i < n; ++i) {
        buf[2 * i] = float(0.5 * std::sin(t->phase));
        buf[2 * i + 1] = -buf[2 * i];
        t->phase += 2 * 3.14159265358979 * t->hz / 48000;
      }
    }
  };
  for (int rate : {44100, 32000, 96000}) {
    twill::Resampler rs;
    rs.reset(48000, rate);
    Tone tone;
    std::vector<float> out(2 * size_t(rate));  // a second, in blocks of odd sizes
    for (size_t done = 0, k = 0; done < size_t(rate); ++k) {
      const int n = int(std::min<size_t>(size_t(rate) - done, 37 + (k * 101) % 600));
      rs.process(&out[2 * done], n, &Tone::pull, &tone);
      done += size_t(n);
    }
    // Pitch: rising zero crossings in the last half second, past the start.
    int rises = 0;
    double peak = 0;
    bool apart = true;
    for (size_t i = size_t(rate / 2) + 1; i < size_t(rate); ++i) {
      if (out[2 * (i - 1)] < 0 && out[2 * i] >= 0) ++rises;
      peak = std::max(peak, double(std::fabs(out[2 * i])));
      apart = apart && std::fabs(out[2 * i] + out[2 * i + 1]) < 1e-4f;
    }
    CHECK_MSG(std::abs(rises - 500) <= 1, "%d Hz: %d rises in half a second (1 kHz is 500)", rate, rises);
    CHECK_MSG(std::fabs(peak - 0.5) < 0.01, "%d Hz: peak %.4f", rate, peak);
    CHECK(apart);
  }
  // 23 kHz is above 44.1 kHz's Nyquist: filtered out, not folded down to 21.1 kHz.
  twill::Resampler rs;
  rs.reset(48000, 44100);
  Tone high;
  high.hz = 23000;
  std::vector<float> out(2 * 44100);
  rs.process(out.data(), 44100, &Tone::pull, &high);
  double sum = 0;
  for (size_t i = 22050; i < 44100; ++i) sum += double(out[2 * i]) * out[2 * i];
  const double db = 10 * std::log10(sum / 22050 / 0.125 + 1e-20);  // against the tone's own power
  CHECK_MSG(db < -40, "23 kHz left %.1f dB", db);
}

// A device at 44.1 kHz: Twill's own output callback, called as the device would, keeps the song at
// its tempo (a second of the device's frames is a second of the song).
void test_output_at_44k() {
  UiDriver ui;
  ui.platform.audio_rate = 44100;
  CHECK(ui.platform.audio_cb != nullptr);
  ui.app.start_or_stop();
  std::vector<float> buf(2 * 441);
  ui.platform.audio_cb(ui.platform.audio_user, buf.data(), 441);  // the engine takes the command
  CHECK(ui.app.engine().playing());
  const twill::Tick start = ui.app.engine().position();
  for (int i = 0; i < 100; ++i) ui.platform.audio_cb(ui.platform.audio_user, buf.data(), 441);  // one second
  const double beats = double(ui.app.engine().position() - start) / twill::kTicksPerQuarter;
  const double want = ui.app.project().tempo / 60.0;
  CHECK_MSG(std::fabs(beats - want) < 0.02, "%.3f beats in a second (want %.3f)", beats, want);
}

constexpr int kEngineRates[] = {24000, 32000, 48000};

std::vector<float> render_at(int rate, const twill::Project& p, double seconds, Recorder* rec = nullptr,
                             const twill::SampleData* sample = nullptr, const twill::Multisample* multi = nullptr) {
  twill::Engine e(16, 0, rate);
  CHECK(e.sample_rate() == rate);
  e.set_observer(rec);
  e.submit(twill::build_snapshot(p, 16, 1, [&](const std::string&) { return sample; },
                                 [&](const std::string&) { return multi; }));
  e.play();
  std::vector<float> out(size_t(seconds * rate) * 2);
  for (size_t pos = 0; pos < out.size() / 2; pos += 256)
    e.render(&out[pos * 2], int(std::min<size_t>(256, out.size() / 2 - pos)));
  return out;
}

float peak_between(const std::vector<float>& st, int rate, double from, double to) {
  float peak = 0;
  for (size_t i = size_t(from * rate); i < size_t(to * rate) && 2 * i < st.size(); ++i)
    peak = std::max(peak, std::fabs(st[2 * i]));
  return peak;
}

double level_db(const std::vector<float>& st, int rate, double from, double to) {
  double sum = 1e-20;
  size_t n = 0;
  for (size_t i = size_t(from * rate); i < size_t(to * rate) && 2 * i < st.size(); ++i, ++n) sum += double(st[2 * i]) * st[2 * i];
  return 10 * std::log10(sum / double(std::max<size_t>(1, n)));
}

void test_decayed_voice_stops_rendering() {
  for (int engine : {6, 8, 13}) {
    twill::Project p = make_project();
    p.tracks[0].macro.engine = engine;
    p.tracks[0].macro.decay = 0.2f;
    p.clips[0].notes = {note_at(0, 60, 16 * Q), note_at(12 * Q, 67, Q)};
    twill::Engine e(16);
    e.submit(twill::build_snapshot(p, 16, 1));
    e.play();
    std::vector<float> out(size_t(8 * kRate) * 2);
    int early = -1, late = -1;
    for (int at = 0; at < 8 * kRate; at += 240) {
      e.render(&out[size_t(at) * 2], 240);
      if (at == kRate / 5) early = e.active_voices();
      if (at == 11 * kRate / 2) late = e.active_voices();
    }
    CHECK_MSG(early == 1, "engine %d: %d voices", engine, early);
    CHECK_MSG(late == 0, "engine %d: %d voices", engine, late);
    const float first = peak_between(out, kRate, 0, 0.3), second = peak_between(out, kRate, 6, 6.3);
    CHECK_MSG(second > first * 0.5f, "engine %d: %g then %g", engine, first, second);
  }
}

void test_quiet_voices_come_back() {
  {
    twill::Project p = make_project();
    p.tracks[0].tone.amp_mode = 1;
    p.tracks[0].tone.decay = 0.4f;
    twill::Lane sustain;
    sustain.param = twill::kParamSustain;
    sustain.set_point(0, 0);
    sustain.set_point(8 * Q, 0);
    sustain.set_point(8 * Q + 1, 1);
    p.clips[0].lanes = {sustain};
    p.clips[0].notes = {note_at(0, 60, 16 * Q)};
    const std::vector<float> out = render(p, 7);
    CHECK_MSG(peak_between(out, kRate, 3, 3.9) < 1e-4f, "%g", peak_between(out, kRate, 3, 3.9));
    CHECK_MSG(peak_between(out, kRate, 6, 7) > 0.05f, "sustain raised: %g", peak_between(out, kRate, 6, 7));
  }
  {
    twill::Project p = make_project();
    p.tracks[0].macro.decay = 1;
    twill::Lane level;
    level.param = twill::kParamLevel;
    level.set_point(0, 0);
    level.set_point(4 * Q, 0);
    level.set_point(4 * Q + 1, 1);
    p.clips[0].lanes = {level};
    p.clips[0].notes = {note_at(0, 60, 16 * Q)};
    const std::vector<float> out = render(p, 4);
    CHECK(peak_between(out, kRate, 0.5, 1.9) < 1e-6f);
    CHECK_MSG(peak_between(out, kRate, 2.1, 2.5) > 0.02f, "level raised: %g", peak_between(out, kRate, 2.1, 2.5));
  }
  {
    twill::Project p = make_project();
    p.tracks[0].tone.amp_mode = 1;
    p.tracks[0].tone.attack = 1;
    p.tracks[0].level = 0.1f;
    p.clips[0].notes = {note_at(0, 60, 16 * Q)};
    p.clips[0].notes[0].velocity = 2;
    const std::vector<float> out = render(p, 7);
    const float early = peak_between(out, kRate, 1.5, 2), late = peak_between(out, kRate, 5.5, 6);
    CHECK_MSG(late > 2.5f * early && early > 0, "slow attack: %g then %g", early, late);
  }
  auto sample = std::make_shared<twill::SampleData>();
  sample->channels = 1;
  sample->frames = 2 * kRate;
  sample->source_rate = kRate;
  for (int i = 0; i < sample->frames; ++i)
    sample->pcm.push_back(i < kRate / 5 || i > 3 * kRate / 2 ? int16_t(16000 * std::sin(0.05 * i)) : int16_t(0));
  for (Tick length : {Q / 2, 8 * Q}) {
    twill::Project p = make_project();
    p.tracks[0].instrument = twill::InstrumentType::Sampler;
    p.tracks[0].sampler.sample = "gap";
    p.tracks[0].tone.release = 1;
    p.clips[0].notes = {note_at(0, 60, length)};
    const std::vector<float> out = render_at(kRate, p, 2, nullptr, sample.get());
    CHECK(peak_between(out, kRate, 0.5, 1.4) == 0);
    CHECK_MSG(peak_between(out, kRate, 1.6, 1.9) > 0.05f, "after the gap: %g", peak_between(out, kRate, 1.6, 1.9));
  }
}

void test_batches_wake_sleeping_voices() {
  twill::Project p;
  const int engines[] = {8, 13, 6, 3};
  auto automate = [](twill::Clip& c, twill::ParamId id, float before, float after, Tick at) {
    twill::Lane lane;
    lane.param = id;
    lane.set_point(0, before);
    lane.set_point(at, before);
    lane.set_point(at + 1, after);
    c.lanes.push_back(lane);
  };
  for (int i = 0; i < 4; ++i) {
    twill::Track t;
    t.voices = 3;
    t.macro.engine = engines[i];
    t.macro.decay = 0.2f;
    t.pan = float(i) * 0.5f - 0.75f;
    if (i >= 2) {
      t.tone.amp_mode = 1;
      t.tone.decay = 0.3f;
      t.tone.sustain = 0;
    }
    if (i == 3) {
      t.tone.filter = twill::FilterType::LowPass;
      t.mods[0].type = twill::ModType::Lfo;
      t.mods[0].dest = twill::kParamDrive;
      t.mods[1].type = twill::ModType::Lfo;
      t.mods[1].dest = twill::kParamResonance;
      t.mods[1].retrigger = false;
    }
    p.tracks.push_back(t);
    twill::Clip& c = p.add_clip(i, 16 * Q);
    c.notes = {note_at(0, 48, 14 * Q), note_at(0, 55, 14 * Q), note_at(i * 7, 60, 14 * Q), note_at(11 * Q + 5, 64, Q)};
    if (i == 0) automate(c, twill::kParamLevel, 0, 1, 7 * Q + 31);
    if (i == 1) automate(c, twill::kParamTimbre, 0.1f, 0.8f, 7 * Q + 31);
    if (i >= 2) automate(c, twill::kParamSustain, 0, 1, 7 * Q + 31 + i * 40);
    p.tracks[size_t(i)].arrangement.push_back(twill::Placement{0, c.id, 0, 16 * Q});
  }
  twill::Engine reference(16), batched(16);
  reference.start_workers(0, nullptr, nullptr, true);
  batched.start_workers(2, nullptr, nullptr, true);
  for (auto* engine : {&reference, &batched}) {
    engine->submit(twill::build_snapshot(p, 16, 1));
    engine->play();
  }
  constexpr int frames = 960;
  std::vector<float> a(size_t(8 * kRate) * 2), b(a.size());
  int fewest = 16;
  for (int at = 0; at < 8 * kRate; at += frames) {
    for (int part = 0; part < frames; part += 12) reference.render(&a[size_t(at + part) * 2], 12);
    batched.render(&b[size_t(at) * 2], frames);
    if (at > 2 * kRate && at < 3 * kRate) fewest = std::min(fewest, batched.active_voices());
    CHECK_MSG(std::memcmp(&a[size_t(at) * 2], &b[size_t(at) * 2], 2 * frames * sizeof(float)) == 0, "frame %d", at);
  }
  CHECK_MSG(fewest == 0, "%d voices rendered while silent", fewest);
  CHECK(peak_between(b, kRate, 2, 3) < 1e-3f);
  CHECK_MSG(peak_between(b, kRate, 4.5, 5) > 0.05f, "sustain raised: %g", peak_between(b, kRate, 4.5, 5));
}

struct TailEnd {
  bool ends = false;
  double seconds = 0;
  float peak = 0;
};

TailEnd tail_end(const std::vector<float>& out, int cut_ms) {
  constexpr size_t kSilence = 4800;
  const size_t before = size_t(cut_ms * kRate / 1000) * 2;
  size_t last = kSilence, zeros = 0;
  for (size_t i = kSilence; i < out.size() && zeros < kSilence; i += 2) {
    const bool silent = out[i] == 0 && out[i + 1] == 0;
    zeros = silent ? zeros + 2 : 0;
    if (!silent) last = i + 2;
  }
  float low = 1, high = -1;
  for (size_t i = last - before; i < last; i += 2) {
    low = std::min(low, out[i]);
    high = std::max(high, out[i]);
  }
  return {zeros >= kSilence, double(last) / 2 / kRate, (high - low) / 2};
}

double ring_seconds(double hz, double q, double db) { return q / (3.14159265 * hz) * db / 8.686; }

twill::SampleData sine_sample(int frames, double step) {
  twill::SampleData tone;
  tone.channels = 1;
  tone.frames = frames;
  for (int i = 0; i < frames; ++i) tone.pcm.push_back(int16_t(std::lround(32000 * std::sin(i * step))));
  return tone;
}

std::vector<float> render_seconds(const twill::Project& p, const twill::SampleData& sample, int seconds, float boost_db = 0) {
  twill::Engine e(16);
  e.set_output_boost_db(boost_db);
  e.submit(twill::build_snapshot(p, 16, 1, [&](const std::string&) { return &sample; }));
  e.play();
  std::vector<float> out(size_t(seconds * kRate) * 2);
  for (size_t at = 0; at < out.size(); at += 480) e.render(&out[at], 240);
  return out;
}

void test_boosted_tails_fade_out() {
  constexpr float kFaint = 1.78e-4f;
  enum Source { Pluck, HeldPluck, Delay, Reverb, SlowTail, PannedTail, Sample, Envelope, OwnTail };
  enum Gain { Mix, Lanes, Boost };
  const twill::SampleData tone = sine_sample(4800, 0.05235988);
  auto resolve = [&](const std::string&) { return &tone; };
  for (int gain : {Mix, Lanes, Boost})
    for (int source : {Pluck, HeldPluck, Delay, Reverb, SlowTail, PannedTail, Sample, Envelope, OwnTail}) {
      twill::Project p = make_project();
      twill::Track& t = p.tracks[0];
      t.macro.engine = source == OwnTail ? 20 : 8;
      t.macro.decay = source == SlowTail || source == PannedTail ? 0.7f : 0.1f;
      t.level = 1;
      p.clips[0].notes = {note_at(0, 45, source == HeldPluck ? 50 * Q : Q / 4)};
      p.clips[0].notes[0].velocity = 127;
      if (source == Delay) t.send_delay = 1;
      if (source == Reverb) t.send_reverb = 1;
      if (source == PannedTail) t.pan = -1;
      if (source == Sample) {
        t.instrument = twill::InstrumentType::Sampler;
        t.sampler.sample = "tone";
        t.sampler.loop = twill::LoopMode::Forward;
        p.clips[0].notes[0].pitch = 60;
      }
      if (source == Envelope) t.tone.amp_mode = 1;
      if (source == Sample || source == Envelope) {
        t.tone.sustain = 1;
        t.tone.release = 0.75f;
      }
      p.mix.delay_feedback = 0.8f;
      p.mix.delay_time = 0.3f;
      p.mix.reverb_size = 0.3f;
      const std::pair<twill::ParamId, float> loud[] = {{twill::kParamCompThreshold, 1.0f},
                                                       {twill::kParamCompRatio, 1.0f},
                                                       {twill::kParamMasterLevel, 1.5f}};
      for (auto [id, value] : loud) {
        if (gain == Lanes) {
          twill::Lane lane;
          lane.param = id;
          lane.set_point(0, value);
          p.clips[0].lanes.push_back(lane);
        } else if (gain == Mix) {
          p.mix.set(id, value);
        }
      }
      twill::Engine e(16);
      e.set_output_boost_db(12);
      e.submit(twill::build_snapshot(p, 16, 1, resolve));
      e.play();
      std::vector<float> out(size_t(30 * kRate) / 240 * 480);
      for (size_t at = 0; at < out.size(); at += 480) e.render(&out[at], 240);
      const TailEnd end = tail_end(out, 20);
      CHECK_MSG(end.ends, "source %d gain %d never ends", source, gain);
      CHECK_MSG(end.seconds > 0.25, "source %d gain %d has no tail", source, gain);
      CHECK_MSG(end.peak < kFaint, "source %d gain %d: cut at %.1f dBFS after %.2f s", source, gain,
                20 * std::log10(end.peak), end.seconds);
    }
}

void test_long_notes_keep_their_tails() {
  const twill::SampleData tone = sine_sample(4800, 0.05235988);
  enum Source { Gate, Envelope, Sample };
  for (int source : {Gate, Envelope, Sample}) {
    auto play = [&](int beats) {
      twill::Project p = make_project(1, 64 * Q, 64 * Q);
      twill::Track& t = p.tracks[0];
      t.macro.engine = source == Gate ? 2 : 8;
      t.macro.decay = 0.8f;
      if (source != Gate) {
        t.tone.amp_mode = 1;
        t.tone.sustain = 1;
        t.tone.release = 0.75f;
      }
      if (source == Sample) {
        t.instrument = twill::InstrumentType::Sampler;
        t.sampler.sample = "tone";
        t.sampler.loop = twill::LoopMode::Forward;
      }
      p.clips[0].notes = {note_at(0, 60, beats * Q)};
      return render_seconds(p, tone, beats / 2 + 2);
    };
    const std::vector<float> brief = play(8), lengthy = play(24);
    const float held = peak_between(lengthy, kRate, 11.8, 12), tail = peak_between(lengthy, kRate, 12.1, 12.3);
    const float expected = peak_between(brief, kRate, 4.1, 4.3);
    CHECK_MSG(expected > 0.003f, "source %d: no tail after 4 s: %g", source, expected);
    CHECK_MSG(tail > expected * 0.5f && tail < expected * 2,
              "source %d: held at %g, tail %g after 12 s and %g after 4 s", source, held, tail, expected);
  }
}

void test_loud_tones_fade_out() {
  constexpr float kFaint = 1.78e-4f;
  const twill::SampleData tone = sine_sample(4800, 0.05235988);
  enum Source { Gate, Envelope, Sample, Drum };
  enum Shape { Plain, Drive, Resonance, SlowResonance, Both };
  for (int source : {Gate, Envelope, Sample, Drum})
    for (int shape : {Plain, Drive, Resonance, SlowResonance, Both}) {
      twill::Project p = make_project();
      twill::Track& t = p.tracks[0];
      t.macro.engine = 8;
      t.macro.decay = 0.3f;
      t.level = 1;
      if (source != Gate) {
        t.tone.amp_mode = 1;
        t.tone.sustain = 1;
        t.tone.release = shape == SlowResonance ? 0.1f : 0.6f;
      }
      if (source == Sample || source == Drum) {
        t.instrument = twill::InstrumentType::Sampler;
        t.sampler.sample = "tone";
        t.sampler.loop = twill::LoopMode::Forward;
      }
      if (shape == Drive || shape == Both) t.tone.drive = 1;
      if (shape >= Resonance) {
        t.tone.filter = twill::FilterType::LowPass;
        t.tone.resonance = 1;
        t.tone.cutoff = shape == SlowResonance ? 0.2f : 0.45f;
      }
      twill::SampleData drum = sine_sample(4 * kRate, 0.05235988);
      p.clips[0].notes = {note_at(0, 60, Q)};
      if (source == Drum) {
        t.sampler.mode = twill::SamplerMode::Kit;
        t.sampler.kit[0].sample = "drum";
        t.sampler.kit[0].decay = 0.6f;
        p.clips[0].notes[0].pitch = twill::kKitFirstNote;
      }
      p.clips[0].notes[0].velocity = 127;
      const std::vector<float> out = render_seconds(p, source == Drum ? drum : tone, 3);
      const TailEnd end = tail_end(out, 10);
      CHECK_MSG(end.ends, "source %d shape %d never ends", source, shape);
      const double released = 0.5 + (shape == SlowResonance ? ring_seconds(80, 20, 40) : 0.251 * 60 / 40);
      const double least = source == Gate ? 0.25 : source == Drum ? 0.45 : released;
      CHECK_MSG(end.seconds > least, "source %d shape %d ends after %.3f s, before %.3f s", source, shape,
                end.seconds, least);
      CHECK_MSG(peak_between(out, kRate, 0, 0.25) > 0.05f, "source %d shape %d has no sound", source, shape);
      CHECK_MSG(end.peak < kFaint, "source %d shape %d: cut at %.1f dBFS after %.2f s", source, shape,
                20 * std::log10(end.peak), end.seconds);
    }
}

void test_slow_releases_fade_out() {
  const twill::SampleData tone = sine_sample(4800, 0.05235988);
  for (bool sampler : {false, true})
    for (float drive : {0.0f, 1.0f}) {
      twill::Project p = make_project();
      twill::Track& t = p.tracks[0];
      t.macro.engine = 8;
      t.level = 1;
      t.tone.amp_mode = 1;
      t.tone.sustain = 1;
      t.tone.release = 1;
      t.tone.drive = drive;
      if (sampler) {
        t.instrument = twill::InstrumentType::Sampler;
        t.sampler.sample = "tone";
        t.sampler.loop = twill::LoopMode::Forward;
      }
      p.clips[0].notes = {note_at(0, 60, Q)};
      p.clips[0].notes[0].velocity = 127;
      const std::vector<float> out = render_seconds(p, tone, 30);
      const TailEnd end = tail_end(out, 20);
      const double fallen_60_db = 0.5 + 10 * 60.0 / 40;
      CHECK_MSG(peak_between(out, kRate, 0, 0.5) > 0.05f, "sampler %d drive %g has no sound", sampler, drive);
      CHECK_MSG(end.ends, "sampler %d drive %g never ends", sampler, drive);
      CHECK_MSG(end.seconds > fallen_60_db, "sampler %d drive %g ends after %.2f s", sampler, drive, end.seconds);
      CHECK_MSG(end.peak < 1.78e-4f, "sampler %d drive %g: cut at %.1f dBFS after %.2f s", sampler, drive,
                20 * std::log10(end.peak), end.seconds);
    }
}

void test_resonant_releases_fade_out() {
  const twill::SampleData tone = sine_sample(4800, 0.1308997);
  for (bool sampler : {false, true})
    for (auto filter : {twill::FilterType::LowPass, twill::FilterType::HighPass})
      for (float drive : {0.0f, 1.0f}) {
        twill::Project p = make_project();
        twill::Track& t = p.tracks[0];
        t.macro.engine = 8;
        t.level = 1;
        t.tone.amp_mode = 1;
        t.tone.sustain = 1;
        t.tone.release = 0.75f;
        t.tone.filter = filter;
        t.tone.cutoff = sampler ? 0.5663f : 0.5646f;
        t.tone.resonance = 1;
        t.tone.drive = drive;
        if (sampler) {
          t.instrument = twill::InstrumentType::Sampler;
          t.sampler.sample = "tone";
          t.sampler.loop = twill::LoopMode::Forward;
        }
        p.clips[0].notes = {note_at(0, sampler ? 60 : 83, Q)};
        p.clips[0].notes[0].velocity = 127;
        const std::vector<float> out = render_seconds(p, tone, 6);
        const TailEnd end = tail_end(out, 100);
        CHECK_MSG(peak_between(out, kRate, 0, 0.5) > 0.05f, "sampler %d filter %d has no sound", sampler, int(filter));
        CHECK_MSG(end.ends, "sampler %d filter %d drive %g never ends", sampler, int(filter), drive);
        CHECK_MSG(end.seconds > 0.5 + 1.5, "sampler %d filter %d drive %g ends after %.2f s", sampler, int(filter),
                  drive, end.seconds);
        CHECK_MSG(end.peak < 2.8e-4f, "sampler %d filter %d drive %g: collapses from %.1f dBFS after %.2f s", sampler,
                  int(filter), drive, 20 * std::log10(end.peak), end.seconds);
      }
}

void test_moving_tones_fade_out() {
  const twill::SampleData tone = sine_sample(4 * kRate, 0.1308997);
  enum Source { Envelope, Sample, Drum };
  for (int source : {Envelope, Sample, Drum})
    for (auto moving : {twill::kParamDrive, twill::kParamResonance, twill::kParamCutoff}) {
      twill::Project p = make_project();
      twill::Track& t = p.tracks[0];
      t.macro.engine = 8;
      t.level = 1;
      t.tone.amp_mode = 1;
      t.tone.sustain = 1;
      t.tone.release = 0.75f;
      t.mods[0].type = twill::ModType::Lfo;
      t.mods[0].dest = moving;
      t.mods[0].shape = twill::LfoShape::Square;
      t.mods[0].rate = 0.884f;
      t.mods[0].depth = 0.5f;
      if (moving == twill::kParamDrive) {
        t.tone.drive = 0.5f;
      } else {
        t.tone.filter = twill::FilterType::LowPass;
        t.tone.cutoff = source == Envelope ? 0.5646f : 0.5663f;
        t.tone.resonance = 0.5f;
      }
      if (moving == twill::kParamCutoff) {
        t.tone.resonance = 1;
        t.mods[0].depth = 0.05f;
        t.tone.cutoff -= t.mods[0].depth;
      }
      p.clips[0].notes = {note_at(0, source == Envelope ? 83 : 60, Q)};
      if (source != Envelope) {
        t.instrument = twill::InstrumentType::Sampler;
        t.sampler.sample = "tone";
        t.sampler.loop = twill::LoopMode::Forward;
      }
      if (source == Drum) {
        t.sampler.mode = twill::SamplerMode::Kit;
        t.sampler.kit[0].sample = "tone";
        t.sampler.kit[0].decay = 0.8f;
        p.clips[0].notes[0].pitch = twill::kKitFirstNote;
      }
      p.clips[0].notes[0].velocity = 127;
      const std::vector<float> out = render_seconds(p, tone, 6);
      const TailEnd end = tail_end(out, 110);
      CHECK_MSG(peak_between(out, kRate, 0, 0.5) > 0.05f, "source %d moving %d has no sound", source, int(moving));
      CHECK_MSG(end.ends, "source %d moving %d never ends", source, int(moving));
      CHECK_MSG(end.seconds > (source == Drum ? 1.2 : 2.0), "source %d moving %d ends after %.2f s", source, int(moving),
                end.seconds);
      CHECK_MSG(end.peak < 5.6e-4f, "source %d moving %d: collapses from %.1f dBFS after %.2f s", source, int(moving),
                20 * std::log10(end.peak), end.seconds);
    }
}

void test_boosted_ringing_fades_out() {
  const twill::SampleData tone = sine_sample(4800, 0.01);
  enum Source { Gate, Envelope, Sample, HeldEnvelope };
  for (int source : {Gate, Envelope, Sample, HeldEnvelope})
    for (float drive : {0.0f, 1.0f})
      for (float cutoff : {0.14f, 0.18f, 0.23f}) {
        twill::Project p = make_project();
        twill::Track& t = p.tracks[0];
        t.macro.engine = 8;
        t.macro.decay = 0.1f;
        t.level = 1;
        t.tone.filter = twill::FilterType::LowPass;
        t.tone.cutoff = cutoff;
        t.tone.resonance = 1;
        t.tone.drive = drive;
        if (source != Gate) {
          t.tone.amp_mode = 1;
          t.tone.attack = 0;
          t.tone.decay = 0.3f;
          t.tone.sustain = source == HeldEnvelope ? 0 : 1;
          t.tone.release = 0;
        }
        if (source == Sample) {
          t.instrument = twill::InstrumentType::Sampler;
          t.sampler.sample = "tone";
          t.sampler.loop = twill::LoopMode::Forward;
        }
        p.clips[0].notes = {note_at(0, source == Sample ? 60 : 36, source == HeldEnvelope ? 8 * Q : Q)};
        p.clips[0].notes[0].velocity = 127;
        const TailEnd end = tail_end(render_seconds(p, tone, 4, 12), 20);
        CHECK_MSG(end.ends, "source %d drive %g cutoff %g never ends", source, drive, cutoff);
        const double ring = ring_seconds(20 * std::pow(1000, cutoff), 20, 40);
        const double least = source == Gate ? 0.25 : source == HeldEnvelope ? ring : 0.5 + ring;
        CHECK_MSG(end.seconds > least, "source %d drive %g cutoff %g ends after %.3f s, before %.3f s", source, drive,
                  cutoff, end.seconds, least);
        CHECK_MSG(end.peak < 1.78e-4f, "source %d drive %g cutoff %g: cut at %.1f dBFS after %.2f s", source, drive,
                  cutoff, 20 * std::log10(end.peak), end.seconds);
      }
}

void test_synth_after_a_drum_keeps_its_level() {
  const twill::SampleData drum = sine_sample(4 * kRate, 0.05235988);
  auto play = [&](bool hit) {
    twill::Project p = make_project(2);
    p.tracks[0].macro.engine = 8;
    p.tracks[0].tone.amp_mode = 1;
    p.tracks[0].tone.sustain = 1;
    p.clips[0].notes = {note_at(4 * Q, 60, 4 * Q)};
    twill::Track& t = p.tracks[1];
    t.instrument = twill::InstrumentType::Sampler;
    t.sampler.mode = twill::SamplerMode::Kit;
    t.sampler.kit[0].sample = "drum";
    t.sampler.kit[0].decay = 0.5f;
    if (hit) p.clips[1].notes = {note_at(0, twill::kKitFirstNote)};
    return peak_between(render_seconds(p, drum, 4), kRate, 3, 3.5);
  };
  const float alone = play(false), after = play(true);
  CHECK_MSG(alone > 0.05f && std::fabs(after - alone) < 0.1f * alone, "alone %g, after a drum %g", alone, after);
}

void test_drum_decay_keeps_its_slope() {
  const twill::SampleData drum = sine_sample(4 * kRate, 0.05235988);
  twill::Project p = make_project();
  twill::Track& t = p.tracks[0];
  t.level = 1;
  t.instrument = twill::InstrumentType::Sampler;
  t.sampler.mode = twill::SamplerMode::Kit;
  t.sampler.kit[0].sample = "drum";
  t.sampler.kit[0].decay = 0.8f;
  t.tone.attack = 0;
  t.tone.sustain = 1;
  p.clips[0].notes = {note_at(0, twill::kKitFirstNote)};
  p.clips[0].notes[0].velocity = 127;
  const std::vector<float> out = render_seconds(p, drum, 4);
  const double seconds = twill::kit_decay_seconds(0.8f);
  auto level = [&](double at) { return 20 * std::log10(peak_between(out, kRate, at, at + 0.02)); };
  const double start = level(0.1);
  for (double share : {0.5, 0.9, 1.1}) {
    const double fell = start - level(0.1 + share * seconds);
    CHECK_MSG(std::fabs(fell - 60 * share) < 2, "%.1f dB down after %.1f of the decay", fell, share);
  }
}

void test_sleeping_voice_wakes_on_the_grid() {
  twill::Project p = make_project();
  p.tracks[0].macro.engine = 8;
  p.tracks[0].macro.decay = 0.2f;
  p.clips[0].notes = {note_at(0, 60, 8 * Q + 1), note_at(12 * Q, 67, Q)};
  auto play = [&](std::vector<int> parts, bool stop) {
    twill::Engine e(1);
    e.submit(twill::build_snapshot(p, 16, 1));
    e.play();
    std::vector<float> out;
    auto advance = [&](int frames) {
      out.resize(out.size() + 2 * size_t(frames));
      e.render(&out[out.size() - 2 * size_t(frames)], frames);
    };
    auto run = [&](int grids) {
      for (int g = 0; g < grids; ++g)
        for (int part : parts) advance(part);
    };
    if (!stop) {
      run(7 * kRate / 12);
      return out;
    }
    run(3 * kRate / 12);
    CHECK(e.active_voices() == 0);
    advance(parts[0]);
    e.stop();
    if (parts.size() > 1) advance(parts[1]);
    run(kRate / 12);
    e.locate(12 * Q);
    e.play();
    run(kRate / 12);
    return out;
  };
  for (bool stop : {false, true}) {
    const std::vector<float> whole = play({12}, stop), split = play({5, 7}, stop);
    CHECK(whole.size() == split.size());
    size_t first = 0;
    while (first < whole.size() && whole[first] == split[first]) ++first;
    CHECK_MSG(first == whole.size(), "stop %d: differs from frame %zu", stop, first / 2);
    CHECK(peak_between(whole, kRate, stop ? 4 : 6, stop ? 4.3 : 6.3) > 0.05f);
  }
}

twill::Project boosted_note(int engine) {
  twill::Project p = make_project();
  p.tracks[0].macro.engine = engine;
  p.tracks[0].level = 0.8f;
  p.clips[0].notes = {note_at(0, 45, Q / 4)};
  p.clips[0].notes[0].velocity = 100;
  p.mix.set(twill::kParamCompThreshold, 1);
  p.mix.set(twill::kParamCompRatio, 1);
  p.mix.set(twill::kParamMasterLevel, 1.5f);
  return p;
}

void test_boosted_leftovers_free_their_voices() {
  for (int engine : {4, 19, 20, 21, 22, 23}) {
    twill::Engine e(16);
    e.set_output_boost_db(12);
    e.submit(twill::build_snapshot(boosted_note(engine), 16, 1));
    e.play();
    float out[24], before = 0;
    int moved = 0, rendered = 0;
    for (int block = 0; block < 12 * kRate / 12; ++block) {
      e.render(out, 12);
      for (int i = 0; i < 24; i += 2) {
        if (std::fabs(out[i] - before) > 1e-5f) moved = block;
        before = out[i];
      }
      if (e.active_voices() > 0) rendered = block;
      else if (block > kRate / 24) break;
    }
    CHECK_MSG(rendered - moved < kRate / 12 / 5, "engine %d rendered %d blocks after its sound stopped moving", engine,
              rendered - moved);
  }
}

void test_boosted_quiet_tail_keeps_playing() {
  twill::Engine e(16);
  e.set_output_boost_db(12);
  e.submit(twill::build_snapshot(boosted_note(3), 16, 1));
  e.play();
  std::vector<float> out(size_t(3 * kRate) * 2);
  for (size_t at = 0; at < out.size(); at += 480) e.render(&out[at], 240);
  CHECK(e.active_voices() == 1);
  float low = 1, high = -1;
  for (size_t i = out.size() - size_t(kRate) / 5; i < out.size(); i += 2) {
    low = std::min(low, out[i]);
    high = std::max(high, out[i]);
  }
  CHECK_MSG((high - low) / 2 > 2e-4f && high < 2e-3f, "tail between %g and %g", low, high);
}

void test_reused_voice_starts_its_envelope_at_once() {
  auto start_of = [&](float release) {
    twill::Project p = make_project();
    p.tracks[0].macro.engine = 8;
    p.tracks[0].macro.harmonics = 0.5f;
    p.tracks[0].macro.timbre = 0.5f;
    p.tracks[0].macro.morph = 0.5f;
    p.tracks[0].level = 0.05f;
    p.tracks[0].tone.amp_mode = 1;
    p.tracks[0].tone.attack = 0;
    p.tracks[0].tone.sustain = 1;
    p.tracks[0].tone.release = release;
    p.clips[0].notes = {note_at(0, 12, Q), note_at(12 * Q, 12, Q)};
    twill::Engine e(1);
    e.submit(twill::build_snapshot(p, 16, 1));
    e.play();
    std::vector<float> out(size_t(7 * kRate) * 2);
    for (size_t at = 0; at < out.size(); at += 480) e.render(&out[at], 240);
    CHECK(peak_between(out, kRate, 0.1, 0.4) > 1e-3f);
    size_t frame = size_t(5.9 * kRate);
    while (frame < size_t(7 * kRate) && std::fabs(out[2 * frame]) < 1.5e-4f) ++frame;
    return int(frame);
  };
  const int silent = start_of(0.05f), faint = start_of(0.6f);
  CHECK_MSG(std::abs(silent - faint) <= 4, "after silence the note starts at frame %d, after a faint tail at %d", silent, faint);
}

void test_live_notes_start_on_the_grid() {
  for (bool sleeping : {false, true})
    for (bool audition : {false, true}) {
      twill::Project p = make_project();
      p.tracks[0].voices = 1;
      p.tracks[0].macro.engine = 8;
      p.tracks[0].macro.decay = 0.2f;
      if (sleeping) p.clips[0].notes = {note_at(0, 60, 14 * Q)};
      auto play = [&](std::vector<int> before, std::vector<int> after) {
        twill::Engine e(1);
        e.submit(twill::build_snapshot(p, 16, 1));
        e.play();
        std::vector<float> out;
        auto advance = [&](int frames) {
          out.resize(out.size() + 2 * size_t(frames));
          e.render(&out[out.size() - 2 * size_t(frames)], frames);
        };
        for (int g = 0; g < 3 * kRate / 12; ++g) advance(12);
        CHECK(e.active_voices() == 0);
        for (int part : before) advance(part);
        if (audition) e.audition(0, 67, 0.5f);
        else e.live_note(0, 67, 100);
        for (int part : after) advance(part);
        for (int g = 0; g < kRate / 12; ++g) advance(12);
        return out;
      };
      const std::vector<float> early = play({5}, {7}), whole = play({12}, {});
      CHECK(early.size() == whole.size());
      size_t first = 0;
      while (first < whole.size() && whole[first] == early[first]) ++first;
      CHECK_MSG(first == whole.size(), "sleeping %d audition %d: differs from frame %zu", sleeping, audition, first / 2);
      CHECK(peak_between(whole, kRate, 3, 3.3) > 0.05f);
    }
}

void test_delay_sleep_matches_awake() {
  twill::Effects sleeping, awake;
  twill::MixSettings mix;
  mix.delay_feedback = 0.3f;
  constexpr int frames = 240;
  std::vector<float> none(2 * frames, 0.0f), in(2 * frames), faint(2 * frames), a(2 * frames), b(2 * frames);
  std::vector<float> slept_peaks, awake_peaks;
  int slept = 0;
  for (int block = 0; block < 6000; ++block) {
    const bool burst = block % 1700 == 0;
    mix.delay_time = block < 380 ? 0.375f : block < 3000 ? 1.0f : 0.25f;
    for (int i = 0; i < 2 * frames; ++i) {
      in[size_t(i)] = burst ? 0.5f * std::sin(0.1f * float(i / 2)) : 0;
      faint[size_t(i)] = in[size_t(i)] + 1e-12f;
      a[size_t(i)] = b[size_t(i)] = 0;
    }
    slept += !sleeping.add_delay(mix, 120, in.data(), a.data(), frames, 4);
    awake.add_delay(mix, 120, faint.data(), b.data(), frames, 4);
    float peak_a = 0, peak_b = 0;
    for (int i = 0; i < 2 * frames; ++i) {
      peak_a = std::max(peak_a, std::fabs(a[size_t(i)]));
      peak_b = std::max(peak_b, std::fabs(b[size_t(i)]));
    }
    slept_peaks.push_back(peak_a);
    awake_peaks.push_back(peak_b);
  }
  CHECK_MSG(slept > 1000, "asleep for %d of 6000 blocks", slept);
  auto follows = [](const std::vector<float>& x, const std::vector<float>& y) {
    int wrong = 0;
    for (size_t i = 1; i + 1 < x.size(); ++i)
      wrong += x[i] > 1.1f * std::max(y[i - 1], std::max(y[i], y[i + 1])) + 1e-4f;
    return wrong;
  };
  CHECK(*std::max_element(awake_peaks.begin(), awake_peaks.end()) > 0.1f);
  CHECK_MSG(follows(slept_peaks, awake_peaks) == 0, "%d blocks only when slept", follows(slept_peaks, awake_peaks));
  CHECK_MSG(follows(awake_peaks, slept_peaks) == 0, "%d blocks lost", follows(awake_peaks, slept_peaks));
}

double pitch_near(const std::vector<float>& st, int rate, double from, double seconds, double near_hz) {
  const int start = int(from * rate), n = int(seconds * rate), centre = int(10 * rate / near_hz);
  std::vector<double> match;
  const int lo = int(centre * 0.945), hi = int(centre * 1.06);
  for (int lag = lo; lag <= hi; ++lag) {
    double ab = 0, aa = 0, bb = 0;
    for (int i = start; i < start + n; ++i) {
      const double a = st[size_t(2 * i)], b = st[size_t(2 * (i + lag))];
      ab += a * b, aa += a * a, bb += b * b;
    }
    match.push_back(ab / std::sqrt(aa * bb + 1e-20));
  }
  const size_t k = size_t(std::max_element(match.begin(), match.end()) - match.begin());
  double lag = lo + double(k);
  if (k > 0 && k + 1 < match.size())
    lag += 0.5 * (match[k - 1] - match[k + 1]) / (match[k - 1] - 2 * match[k] + match[k + 1]);
  return 10 * rate / lag;
}

double cents(double hz, double want) { return 1200 * std::log2(hz / want); }

void test_engine_rates_timing() {
  for (int rate : kEngineRates) {
    auto check = [&](const twill::Project& p, double length, const std::vector<double>& want) {
      Recorder rec;
      render_at(rate, p, length, &rec);
      CHECK_MSG(rec.ons.size() == want.size(), "%d Hz: %zu notes, want %zu", rate, rec.ons.size(), want.size());
      for (size_t i = 0; i < std::min(want.size(), rec.ons.size()); ++i)
        CHECK_MSG(near_exact(rec.ons[i].sample, want[i] * rate), "%d Hz: note %zu at %.4f s, want %.4f s", rate, i,
                  double(rec.ons[i].sample) / rate, want[i]);
    };
    twill::Project p = make_project();
    p.clips[0].notes = {note_at(0), note_at(Q), note_at(2 * Q + Q / 2)};
    check(p, 2, {0, 0.5, 1.25});
    p.tempo = 90;
    check(p, 2, {0, 60.0 / 90, 2.5 * 60 / 90});
    p.tempo = 120;
    p.tracks[0].timing_ms = 50;
    check(p, 2, {0.05, 0.55, 1.3});
    p.tracks[0].timing_ms = 0;
    p.loop = true;
    p.loop_start = 0;
    p.loop_end = 4 * Q;
    check(p, 4.2, {0, 0.5, 1.25, 2, 2.5, 3.25, 4});
  }
}

void test_engine_rates_synth_pitch() {
  struct Case {
    int engine;
    float harmonics;
  };
  for (const Case& c : {Case{8, 0.5f}, Case{10, 0.5f}, Case{13, 0.5f}, Case{19, 0.25f}, Case{20, 0.3f}})
    for (int rate : kEngineRates)
      for (int pitch : {45, 69, 81}) {
        twill::Project p = make_project();
        p.tracks[0].macro.engine = c.engine;
        p.tracks[0].macro.harmonics = c.harmonics;
        p.tracks[0].macro.timbre = 0.3f;
        p.tracks[0].macro.morph = 0.6f;
        p.clips[0].notes = {note_at(0, uint8_t(pitch), 2 * Q)};
        const double want = 440 * std::pow(2.0, (pitch - 69) / 12.0);
        const double got = pitch_near(render_at(rate, p, 0.7), rate, 0.1, 0.15, want);
        CHECK_MSG(std::fabs(cents(got, want)) < 12, "engine %d at %d Hz, note %d: %.2f Hz, want %.2f", c.engine, rate, pitch,
                  got, want);
      }
}

std::vector<float> voice_over_used_memory(int engine, int rate, int fill) {
  {
    std::vector<std::unique_ptr<unsigned char[]>> used;
    for (int i = 0; i < 64; ++i) {
      used.emplace_back(new unsigned char[sizeof(plaits::Voice)]);
      std::memset(used.back().get(), fill, sizeof(plaits::Voice));
      asm volatile("" : : "r"(used.back().get()) : "memory");
    }
  }
  twill::PlaitsVoice v(rate);
  twill::MacroParams p;
  p.engine = engine;
  p.note = 69;
  v.note_on();
  std::vector<float> main(static_cast<size_t>(rate / 10)), aux(main.size());
  v.render(p, main.data(), aux.data(), int(main.size()));
  main.insert(main.end(), aux.begin(), aux.end());
  return main;
}

void test_voice_ignores_used_memory() {
  for (int rate : kEngineRates)
    for (int engine = 0; engine < twill::PlaitsVoice::kNumEngines; ++engine) {
      const std::vector<float> fresh = voice_over_used_memory(engine, rate, 0);
      const std::vector<float> used = voice_over_used_memory(engine, rate, 0xff);
      CHECK_MSG(fresh == used, "engine %d at %d Hz sounds different in memory used before", engine, rate);
    }
}

void test_engine_rates_all_engines() {
  for (int engine = 0; engine < twill::PlaitsVoice::kNumEngines; ++engine) {
    double early[3], late[3];
    for (int k = 0; k < 3; ++k) {
      twill::PlaitsVoice v(kEngineRates[k]);
      v.seed_random(5);
      twill::MacroParams p;
      p.engine = engine;
      p.note = 48;
      v.note_on();
      const int frames = kEngineRates[k] * 6 / 10;
      std::vector<float> main(static_cast<size_t>(frames)), aux(static_cast<size_t>(frames)), st;
      v.render(p, main.data(), aux.data(), frames);
      for (float x : main) st.insert(st.end(), {x, x});
      early[k] = level_db(st, kEngineRates[k], 0, 0.2);
      late[k] = level_db(st, kEngineRates[k], 0.3, 0.6);
    }
    const bool noisy = engine >= 16 && engine <= 19;
    for (int k = 0; k < 2; ++k) {
      const double limit = noisy ? 7 : 2;
      CHECK_MSG(std::fabs(early[k] - early[2]) < limit, "engine %d at %d Hz: %.1f dB, %.1f at 48 kHz", engine, kEngineRates[k],
                early[k], early[2]);
      if (late[2] > -60)
        CHECK_MSG(std::fabs(late[k] - late[2]) < limit + 1, "engine %d at %d Hz, fading: %.1f dB, %.1f at 48 kHz", engine,
                  kEngineRates[k], late[k], late[2]);
    }
  }
}

void test_engine_rates_high_notes() {
  struct Case {
    int engine;
    float note, harmonics, timbre, morph;
    bool fundamental;
  };
  for (const Case& c : {Case{11, 84, 0.5f, 0.5f, 1, false}, Case{21, 96, 1, 0.3f, 0.5f, false},
                        Case{1, 72, 0.5f, 0.7f, 0.5f, true}, Case{5, 102, 0.1f, 0.6f, 0.2f, true},
                        Case{14, 84, 0.1f, 0.6f, 0.95f, false}}) {
    double level[3];
    for (int k = 0; k < 3; ++k) {
      const int rate = kEngineRates[k];
      twill::PlaitsVoice v(rate);
      v.seed_random(5);
      twill::MacroParams p;
      p.engine = c.engine;
      p.note = c.note;
      p.harmonics = c.harmonics;
      p.timbre = c.timbre;
      p.morph = c.morph;
      p.use_lpg = false;
      v.note_on();
      std::vector<float> out(size_t(rate) / 5), aux(out.size());
      v.render(p, out.data(), aux.data(), int(out.size()));
      double s = 0, co = 0, power = 0;
      const double turn = 2 * M_PI * 440 * std::pow(2.0, (c.note - 69) / 12.0) / rate;
      for (size_t i = 0; i < out.size(); ++i) {
        const double w = 0.5 - 0.5 * std::cos(2 * M_PI * double(i) / double(out.size()));
        s += w * out[i] * std::sin(turn * double(i));
        co += w * out[i] * std::cos(turn * double(i));
        power += double(out[i]) * out[i];
      }
      const double n = double(out.size());
      level[k] = 10 * std::log10(c.fundamental ? 8 * (s * s + co * co) / (n * n) : power / n);
    }
    for (int k = 0; k < 2; ++k)
      CHECK_MSG(std::fabs(level[k] - level[2]) < 2, "engine %d, note %.0f at %d Hz: %.1f dB, %.1f at 48 kHz", c.engine,
                c.note, kEngineRates[k], level[k], level[2]);
  }
}

void test_engine_rates_sampler() {
  std::string err;
  const std::vector<uint8_t> w = sine_wav(48000, 2, 1.0f);
  const auto sine = twill::decode_sample(w.data(), w.size(), "s", err);
  auto ticks = std::make_shared<twill::SampleData>();
  std::vector<float> d(14400, 0.0f);
  d[4800] = d[7200] = 0.9f;
  ticks->set_from_float(d, 1);
  for (int rate : kEngineRates) {
    SamplerFixture f(sine);
    f.p.tracks[0].tone.attack = 0;
    f.p.clips[0].notes = {note_at(0, 60, 8 * Q)};
    std::vector<float> out = render_at(rate, f.p, 2, nullptr, sine.get());
    const double root = pitch_near(out, rate, 0.1, 0.1, 440);
    CHECK_MSG(std::fabs(cents(root, 440)) < 2, "%d Hz: the root plays at %.2f Hz", rate, root);
    CHECK_MSG(peak_between(out, rate, 0.95, 0.99) > 0.1f && peak_between(out, rate, 1.01, 1.9) == 0,
              "%d Hz: a second of sample: %.3f before its end, %.3f after", rate, peak_between(out, rate, 0.95, 0.99),
              peak_between(out, rate, 1.01, 1.9));
    f.p.clips[0].notes = {note_at(0, 72, 8 * Q)};
    out = render_at(rate, f.p, 1, nullptr, sine.get());
    const double octave = pitch_near(out, rate, 0.1, 0.1, 880);
    CHECK_MSG(std::fabs(cents(octave, 880)) < 2, "%d Hz: an octave up at %.2f Hz", rate, octave);
    CHECK(peak_between(out, rate, 0.45, 0.49) > 0.1f && peak_between(out, rate, 0.51, 0.9) == 0);

    twill::Multisample m;
    twill::Zone z;
    z.sample = "ticks.wav";
    z.root = 60;
    z.loop = true;
    z.loop_start = 4800;
    z.loop_end = 9599;
    m.zones.push_back(z);
    f.p.tracks[0].sampler.mode = twill::SamplerMode::Multi;
    f.p.tracks[0].sampler.preset = "x.dspreset";
    f.p.clips[0].notes = {note_at(0, 60, 8 * Q)};
    out = render_at(rate, f.p, 1.02, nullptr, ticks.get(), &m);
    std::vector<double> heard;
    for (int i = 1; i + 1 < rate; ++i) {
      const float x = std::fabs(out[size_t(2 * i)]);
      if (x > 0.1f && x >= std::fabs(out[size_t(2 * i - 2)]) && x > std::fabs(out[size_t(2 * i + 2)]))
        heard.push_back((i - twill::Engine::kOutputDelay) / double(rate));
    }
    CHECK_MSG(heard.size() == 18, "%d Hz: %zu clicks in a second of the loop", rate, heard.size());
    for (size_t i = 0; i < heard.size(); ++i)
      CHECK_MSG(std::fabs(heard[i] - (0.1 + 0.05 * double(i))) < 1.5 / rate, "%d Hz: click %zu at %.5f s", rate, i, heard[i]);
  }
}

void test_engine_rates_envelope() {
  auto flat = std::make_shared<twill::SampleData>();
  flat->set_from_float(std::vector<float>(96000, 0.3f), 1);
  for (int rate : kEngineRates) {
    SamplerFixture f(flat);
    f.p.tracks[0].tone.attack = twill::env_value(0.2f);
    f.p.tracks[0].tone.sustain = 1;
    f.p.tracks[0].tone.release = twill::env_value(0.3f);
    f.p.clips[0].notes = {note_at(0, 60, 2 * Q)};    const std::vector<float> out = render_at(rate, f.p, 1.8, nullptr, flat.get());
    const float full = peak_between(out, rate, 0.8, 0.9);
    auto crosses = [&](double from, float level, bool up) {
      for (int i = int(from * rate); 2 * size_t(i) < out.size(); ++i)
        if ((out[size_t(2 * i)] > level) == up) return double(i - twill::Engine::kOutputDelay) / rate;
      return -1.0;
    };
    const double half = crosses(0.01, 0.5f * full, true);
    CHECK_MSG(std::fabs(half - 0.1) < 0.003, "%d Hz: a 0.2 s attack is halfway at %.4f s", rate, half);
    const double tenth = crosses(1.01, 0.1f * full, false) - 1;    CHECK_MSG(std::fabs(tenth - 0.15) < 0.004, "%d Hz: a 0.3 s release is at a tenth after %.4f s", rate, tenth);
  }
}

void test_engine_rates_lfo() {
  std::string err;
  const std::vector<uint8_t> w = sine_wav(48000, 2, 3.0f);
  const auto sine = twill::decode_sample(w.data(), w.size(), "s", err);
  for (int run = 0; run < 6; ++run) {
    const int rate = kEngineRates[run / 2];
    SamplerFixture f(sine);
    f.p.clips[0].notes = {note_at(0, 60, 4 * Q)};
    twill::Modulator& lfo = f.p.tracks[0].mods[0];
    lfo.type = twill::ModType::Lfo;
    lfo.dest = twill::kParamPitch;
    lfo.depth = 0.5f;
    lfo.shape = twill::LfoShape::Square;
    lfo.retrigger = run % 2 == 0;    lfo.rate = std::log(2.0f / 0.05f) / std::log(400.0f);
const std::vector<float> out = render_at(rate, f.p, 1.7, nullptr, sine.get());
    for (int half = 0; half < 6; ++half) {
      const double from = 0.25 * half + 0.03;
      int rises = 0;
      for (int i = int(from * rate) + 1; i < int((from + 0.19) * rate); ++i)
        rises += out[size_t(2 * i - 2)] < 0 && out[size_t(2 * i)] >= 0;
      const double want = half % 2 ? 220 : 880;
      CHECK_MSG(std::fabs(rises / 0.19 - want) < 0.05 * want, "%d Hz: %.0f Hz in half cycle %d, want %.0f", rate, rises / 0.19, half,
                want);
    }
  }
}

void test_engine_rates_effects() {
  auto wet = [](int rate, int which, float delay_time, double burst, double seconds) {
    twill::Effects fx(rate);
    twill::MixSettings m;
    m.delay_time = delay_time;
    m.delay_feedback = 0;
    const int n = 200;
    std::vector<float> in(2 * n), none(2 * n, 0.0f), out(2 * n), all;
    for (int b = 0; b * n < int(seconds * rate); ++b) {
      for (int i = 0; i < n; ++i) {
        const double t = double(b * n + i) / rate;
        in[size_t(2 * i)] = in[size_t(2 * i + 1)] = t < burst ? 0.5f * float(std::sin(6.283185307 * 500 * t)) : 0;
      }
      std::fill(out.begin(), out.end(), 0.0f);
      fx.process(m, 120, none.data(), which == 1 ? in.data() : none.data(), which == 2 ? in.data() : none.data(), out.data(), n);
      all.insert(all.end(), out.begin(), out.end());
    }
    return all;
  };
  double early[3], late[3];
  for (int k = 0; k < 3; ++k) {
    const int rate = kEngineRates[k];
    for (const auto& c : {std::make_pair(0.0f, 0.0625), std::make_pair(1.0f, 2.0)}) {      const std::vector<float> out = wet(rate, 1, c.first, 0.004, c.second + 0.1);
      int first = 0;
      while (size_t(2 * first) < out.size() && std::fabs(out[size_t(2 * first)]) < 0.02f) ++first;
      CHECK_MSG(std::fabs(double(first) / rate - c.second) < 0.0005, "%d Hz: echo after %.5f s, want %.5f", rate,
                double(first) / rate, c.second);
    }
    const std::vector<float> tail = wet(rate, 2, 0.5f, 0.2, 2.5);
    early[k] = level_db(tail, rate, 0.4, 0.8);
    late[k] = level_db(tail, rate, 2.0, 2.4);
  }
  for (int k = 0; k < 2; ++k) {
    CHECK_MSG(std::fabs(early[k] - early[2]) < 1.5, "%d Hz: reverb at %.1f dB, %.1f at 48 kHz", kEngineRates[k], early[k], early[2]);
    CHECK_MSG(std::fabs((early[k] - late[k]) - (early[2] - late[2])) < 2, "%d Hz: the reverb falls %.1f dB, %.1f at 48 kHz",
              kEngineRates[k], early[k] - late[k], early[2] - late[2]);
  }
}

void test_engine_rates_preview() {
  std::string err;
  const std::vector<uint8_t> w = sine_wav(48000, 2, 0.5f);
  const auto sine = twill::decode_sample(w.data(), w.size(), "s", err);
  for (int rate : kEngineRates) {
    twill::Engine e(4, 0, rate);
    e.submit(twill::build_snapshot(make_project(), 16, 1));
    e.preview(sine.get());
    std::vector<float> out(size_t(rate) * 2);
    for (int at = 0; at < rate; at += 100) e.render(&out[size_t(2 * at)], 100);
    const double hz = pitch_near(out, rate, 0.1, 0.1, 440);
    CHECK_MSG(std::fabs(cents(hz, 440)) < 2, "%d Hz: a preview at %.2f Hz", rate, hz);
    CHECK_MSG(peak_between(out, rate, 0.45, 0.49) > 0.1f && peak_between(out, rate, 0.51, 1) == 0, "%d Hz: half a second of preview",
              rate);
  }
}

void test_engine_rates_load() {
  for (int rate : kEngineRates) {
    twill::Engine e(4, 0, rate);
    twill::Project p = make_project();
    p.clips[0].notes = {note_at(0)};
    e.submit(twill::build_snapshot(p, 16, 1));
    e.play();
    std::vector<float> buf(2 * 12000);
    e.render(buf.data(), 12000);
    CHECK(e.last_block_us() > 10);
    const double lasts_us = 12000 * 1e6 / rate;
    CHECK_MSG(std::fabs(e.load_highest() - e.last_block_us() / lasts_us) < 1e-6, "%d Hz: load %g for %u us of %.0f", rate,
              e.load_highest(), unsigned(e.last_block_us()), lasts_us);
  }
}

void test_resampler_up() {
  struct Tone {
    double phase = 0, step = 0;
    int calls = 0, most = 0;
    static void pull(void* u, float* buf, int n) {
      Tone* t = static_cast<Tone*>(u);
      ++t->calls;
      t->most = std::max(t->most, n);
      for (int i = 0; i < n; ++i) {
        buf[2 * i] = float(0.5 * std::sin(t->phase));
        buf[2 * i + 1] = -buf[2 * i];
        t->phase += t->step;
      }
    }
  };
  constexpr double kTau = 6.283185307179586;
  for (int rate : {24000, 32000})
    for (double hz : {1000.0, 0.3 * rate}) {
      twill::Resampler rs;
      rs.reset(rate, 48000);
      Tone tone;
      tone.step = kTau * hz / rate;
      std::vector<float> out(2 * 48000);
      const int block = 480;
      for (int at = 0; at < 48000; at += block) {
        tone.calls = 0;
        rs.process(&out[size_t(2 * at)], block, &Tone::pull, &tone);
        CHECK(tone.calls <= 1);      }
      CHECK_MSG(tone.most < 1.5 * block * rate / 48000 + 1, "%d Hz: %d frames asked for at once", rate, tone.most);
      double c = 0, s = 0, all = 0;
      for (int i = 24000; i < 48000; ++i) {
        const double x = out[size_t(2 * i)];
        c += x * std::cos(kTau * hz * i / 48000);
        s += x * std::sin(kTau * hz * i / 48000);
        all += x * x;
      }
      const double power = 2 * (c * c + s * s) / 24000;
      CHECK_MSG(std::fabs(std::sqrt(2 * power / 24000) - 0.5) < 0.02, "%d Hz: a %.0f Hz tone comes out at %.3f", rate, hz,
                std::sqrt(2 * power / 24000));
      CHECK_MSG((all - power) / all < 1e-6, "%d Hz: %.1f dB beside a %.0f Hz tone", rate, 10 * std::log10((all - power) / all), hz);
      CHECK(std::fabs(out[60000] + out[60001]) < 1e-4f);
    }
}

struct RateApp {
  struct Device : twill::NullPlatform {
    int refuse = 0;
    bool open = false;
    bool audio_open(int rate, int block, twill::AudioCallback callback, void* user) override {
      asked_rate = rate;
      NullPlatform::audio_open(rate, block, callback, user);
      ++opens;
      open = refuse == 0;
      if (refuse > 0) --refuse;
      return open;
    }
    void audio_close() override { open = false; }
    int asked_rate = 0, opens = 0;
  } device;
  std::unique_ptr<twill::App> app;
  twill::Canvas canvas;
  explicit RateApp(const char* settings = nullptr) {
    device.engine_rates = true;
    canvas.resize(960, 544);
    twill::Project p = make_project(2, 4 * Q, 4 * Q);
    p.clips[0].notes = {note_at(0, 45, Q), note_at(2 * Q, 57, Q)};
    p.clips[1].notes = {note_at(Q, 69, Q)};
    p.tracks[0].macro.engine = 17;
    p.tracks[1].macro.engine = 19;
    device.write_file(twill::App::kAutosaveName, twill::save_project(p));
    if (settings) device.write_file("settings.txt", std::vector<uint8_t>(settings, settings + std::strlen(settings)));
    app = std::make_unique<twill::App>(device);
    app->start();
    app->frame({}, canvas);
  }
  ~RateApp() { app->stop(); }
  std::vector<float> hear(double seconds) {
    std::vector<float> all;
    const int frames = device.opened_block;
    while (all.size() < 2 * size_t(seconds * 48000)) {
      float block[2 * 1024]{};
      device.audio_cb(device.audio_user, block, frames);
      all.insert(all.end(), block, block + 2 * frames);
    }
    return all;
  }
  void frame(uint32_t held = 0) {
    twill::InputState in{};
    in.held = held;
    app->frame(in, canvas);
  }
  std::string row(const char* label, uint32_t button = 0) {
    if (!app->inspector_open()) app->open_main_menu();
    int i = 0;
    for (const auto& field : app->inspector_fields()) {
      if (field.label == label) {
        app->select_inspector_row(i);
        if (button) {
          frame(button);
          frame();
        }
        return app->inspector_fields()[size_t(i)].value();
      }
      ++i;
    }
    return "(no row)";
  }
};

void test_engine_rate_setting() {
  RateApp t;
  const std::vector<uint8_t> song = twill::save_project(t.app->project());
  CHECK(t.app->engine().sample_rate() == 48000);
  CHECK(t.row("Engine rate") == "48 kHz");
  std::vector<int> seen;
  for (int i = 0; i < 3; ++i) {
    const std::string text = t.row("Engine rate", twill::kLeft);
    seen.push_back(t.app->engine().sample_rate());
    CHECK_MSG(text == std::to_string(seen.back() / 1000) + " kHz", "%s at %d Hz", text.c_str(), seen.back());
  }
  CHECK((seen == std::vector<int>{32000, 24000, 48000}));
  CHECK(t.row("Engine rate", twill::kRight) == "24 kHz");
  CHECK(t.device.open && t.device.asked_rate == 48000);
  CHECK(twill::save_project(t.app->project()) == song);
  const std::vector<uint8_t> saved = t.device.files.at("settings.txt");
  RateApp again(std::string(saved.begin(), saved.end()).c_str());
  CHECK(again.app->engine().sample_rate() == 24000 && again.app->engine_rate() == 24000);
  RateApp odd("theme=dark\nengine_rate=16000\n");
  CHECK(odd.app->engine().sample_rate() == 48000);
  twill::NullPlatform elsewhere;
  elsewhere.write_file("settings.txt", saved);
  twill::App plain(elsewhere);
  plain.start();
  CHECK(plain.engine().sample_rate() == 48000 && plain.engine_rate() == 48000);
  plain.open_main_menu();
  for (const auto& field : plain.inspector_fields()) CHECK(field.label != "Engine rate");
  plain.stop();
}

void test_engine_rate_waits_for_stop() {
  RateApp t;
  t.app->play_from(0);
  t.hear(0.7);
  CHECK(t.app->engine().playing());
  const twill::Tick at = t.app->engine().position();
  t.app->set_engine_rate(24000);
  t.frame();
  CHECK(t.app->engine().sample_rate() == 48000 && t.app->engine().playing() && t.app->engine().position() == at);
  const std::string waiting = t.app->engine_rate_text();
  CHECK_MSG(waiting.find("48") != std::string::npos && waiting.find("24") != std::string::npos, "%s", waiting.c_str());
  t.app->set_engine_rate(48000);
  CHECK(t.app->engine_rate_text() == "48 kHz");
  t.app->set_engine_rate(32000);
  t.app->start_or_stop();
  t.hear(0.02);
  const twill::Tick stopped = t.app->engine().position();
  t.frame();
  CHECK(t.app->engine().sample_rate() == 32000 && t.app->engine_rate_text() == "32 kHz");
  t.hear(0.02);
  CHECK(t.app->engine().position() == stopped);
}

void test_engine_rate_change_fails() {
  RateApp t;
  t.app->set_engine_rate(32000);
  const std::vector<uint8_t> before = t.device.files.at("settings.txt");
  t.device.refuse = 1;
  t.app->set_engine_rate(24000);
  CHECK(t.app->engine().sample_rate() == 32000 && t.app->engine_rate() == 32000);
  CHECK(t.device.open && t.app->audio_ok());
  CHECK(!t.app->message_text().empty());
  CHECK(t.device.files.at("settings.txt") == before);
  t.app->play_from(0);
  CHECK(level_db(t.hear(0.5), 48000, 0.1, 0.4) > -60);
}

void test_engine_rate_at_the_device() {
  for (int rate : kEngineRates) {
    RateApp t;
    t.app->set_engine_rate(rate);
    twill::Track track = t.app->project().tracks[1];
    track.macro.engine = 10;
    track.macro.timbre = 0;
    t.app->history().change_track(1, track);
    twill::Track quiet = t.app->project().tracks[0];
    quiet.mute = true;
    t.app->history().change_track(0, quiet);
    t.frame();
    t.app->play_from(0);
    t.hear(0.02);
    const twill::Tick from = t.app->engine().position();
    const uint64_t renders = t.app->engine().callbacks();
    const std::vector<float> out = t.hear(1.024);
    const double beats = double(t.app->engine().position() - from) / Q;
    CHECK_MSG(std::fabs(beats - 2.048) < 0.01, "%d Hz: %.4f beats in 1.024 s at 120 BPM", rate, beats);
    CHECK(t.app->engine().callbacks() - renders == out.size() / 2 / size_t(t.device.opened_block));
    const double hz = pitch_near(out, 48000, 0.55, 0.1, 440);
    CHECK_MSG(std::fabs(cents(hz, 440)) < 4, "%d Hz: note 69 heard at %.2f Hz", rate, hz);
  }
}

void test_engine_rate_leaves_renders() {
  RateApp fresh, used;
  used.app->set_engine_rate(24000);
  used.app->play_from(0);
  used.hear(0.5);
  CHECK(used.app->engine().sample_rate() == 24000);
  const std::vector<float> want = fresh.app->render_offline(fresh.app->project(), true);
  const std::vector<float> got = used.app->render_offline(used.app->project(), true);
  CHECK_MSG(want.size() == 2 * size_t(5 * 48000), "a 2 s song and 3 s of tail: %zu frames", want.size() / 2);
  CHECK(peak_between(want, 48000, 0, 2) > 0.01f);
  CHECK(got == want);
}

twill::Project ringing_song(int steps, int tracks = 8) {
  twill::Project p = make_project(tracks, 16 * Q, 16 * Q);
  p.tempo = 240;
  for (int t = 0; t < tracks; ++t) {
    twill::Track& track = p.tracks[size_t(t)];
    track.instrument = twill::InstrumentType::Sampler;
    track.sampler.sample = "samples/ring.wav";
    track.sampler.loop = twill::LoopMode::Forward;
    track.voices = 8;
    track.level = 0.05f;
    track.tone.release = 1;
    p.clips[size_t(t)].notes.clear();
    for (int s = 0; s < steps; ++s)
      p.clips[size_t(t)].notes.push_back(note_at(s * Q / 4, uint8_t(36 + (s * 5 + t * 7) % 48), Q / 8));
  }
  return p;
}

void test_voice_limit_is_the_most_that_sound() {
  std::string err;
  const std::vector<uint8_t> wav = sine_wav(48000, 1, 1.0f);
  const auto sine = twill::decode_sample(wav.data(), wav.size(), "s", err);
  const int steps = 36;
  const twill::Project p = ringing_song(steps);
  for (int limit : {1, 16, 65, 256}) {
    std::vector<float> alone;
    for (int helpers : {0, 2}) {
      twill::Engine e(limit);
      e.start_workers(helpers, nullptr, nullptr, helpers > 0);
      e.submit(twill::build_snapshot(p, 16, 1, [&](const std::string&) { return sine.get(); }));
      e.play();
      std::vector<float> out;
      int most = 0;
      for (int step = 0; step < steps; ++step)
        for (int block = 0; block < 5; ++block) {
          float buf[2 * 600];
          e.render(buf, 600);
          out.insert(out.end(), buf, buf + 1200);
          if (block >= 1) most = std::max(most, e.active_voices());
        }
      CHECK_MSG(most == limit, "limit %d, %d helpers: %d voices at once", limit, helpers, most);
      CHECK_MSG(e.voices_stolen() > 0, "limit %d: no notes cut", limit);
      if (!helpers) alone = out;
      else CHECK_MSG(out == alone, "limit %d: helpers change the sound", limit);
    }
  }
}

void ring_in(RateApp& t, const twill::Project& p) {
  t.device.write_file("samples/ring.wav", sine_wav(48000, 1, 1.0f));
  t.app->project() = p;
  t.frame();
}

void settle(RateApp& t) {
  t.device.advance_ms(1000);
  t.frame();
}

std::string settings_of(const RateApp& t) {
  const std::vector<uint8_t>& saved = t.device.files.at("settings.txt");
  return std::string(saved.begin(), saved.end());
}

void test_voice_limit_setting() {
  RateApp t;
  CHECK(t.row("Voice limit") == "16" && t.app->engine().max_voices() == 16);
  CHECK(t.row("Voice limit", twill::kRight) == "17");
  std::string text;
  for (int i = 0; i < 20; ++i) text = t.row("Voice limit", twill::kR | twill::kLeft);
  CHECK_MSG(text == "1", "%s", text.c_str());
  const int opened = t.device.opens;
  for (int n = 2; n <= 256; ++n) {
    text = t.row("Voice limit", twill::kRight);
    CHECK_MSG(text == std::to_string(n), "%s after %d", text.c_str(), n - 1);
  }
  CHECK(t.row("Voice limit", twill::kRight) == "256");
  CHECK_MSG(t.device.opens == opened, "%d audio restarts while choosing", t.device.opens - opened);
  int presses = 0;
  while (t.row("Voice limit") != "1" && ++presses < 40) t.row("Voice limit", twill::kR | twill::kLeft);
  CHECK_MSG(presses <= 20, "%d big steps from 256 to 1", presses);
  presses = 0;
  while (t.row("Voice limit") != "256" && ++presses < 40) t.row("Voice limit", twill::kR | twill::kRight);
  CHECK_MSG(presses <= 20, "%d big steps from 1 to 256", presses);
  for (int limit : {1, 65, 256}) {
    t.app->set_voice_limit(limit);
    settle(t);
    CHECK(t.app->engine().max_voices() == limit && t.device.open);
    RateApp again(settings_of(t).c_str());
    CHECK(again.app->engine().max_voices() == limit && again.row("Voice limit") == std::to_string(limit));
  }
  t.app->set_voice_limit(40);
  t.app->close_inspector();
  t.frame();
  CHECK(t.app->engine().max_voices() == 40);
  t.app->set_voice_limit(41);
  t.app->stop();
  CHECK(RateApp(settings_of(t).c_str()).app->engine().max_voices() == 41);
}

void test_voice_limit_untouched_follows_the_device() {
  RateApp t;
  t.app->set_dark_mode(!t.app->dark_mode());
  const std::string saved = settings_of(t);
  twill::NullPlatform bigger;
  bigger.voices = 48;
  bigger.write_file("settings.txt", std::vector<uint8_t>(saved.begin(), saved.end()));
  twill::App app(bigger);
  app.start();
  CHECK(app.engine().max_voices() == 48);
  app.stop();
}

void test_voice_limit_bad_settings() {
  for (const char* value : {"", "257", "+8", "12x", "99999999999999999999"}) {
    RateApp t((std::string("theme=dark\nvoice_limit=") + value + "\nboost=6\n").c_str());
    CHECK_MSG(t.app->engine().max_voices() == 16, "\"%s\" gives %d voices", value, t.app->engine().max_voices());
    CHECK(t.app->dark_mode() && t.app->output_boost_db() == 6);
  }
}

void test_voice_limit_waits_for_stop() {
  RateApp t;
  t.app->play_from(0);
  t.hear(0.7);
  const twill::Tick at = t.app->engine().position();
  t.app->set_voice_limit(256);
  settle(t);
  CHECK(t.app->engine().playing() && t.app->engine().max_voices() == 16 && t.app->engine().position() == at);
  const std::string waiting = t.app->voice_limit_text();
  CHECK_MSG(waiting.find("16") != std::string::npos && waiting.find("256") != std::string::npos, "%s", waiting.c_str());
  t.app->start_or_stop();
  t.hear(0.02);
  const twill::Tick stopped = t.app->engine().position();
  t.frame();
  CHECK(t.app->engine().max_voices() == 256 && t.app->voice_limit_text() == "256");
  t.hear(0.02);
  CHECK(t.app->engine().position() == stopped);
  t.app->play_from(0);
  CHECK(level_db(t.hear(0.5), 48000, 0.1, 0.4) > -60);
}

void test_voice_limit_change_fails() {
  RateApp t;
  t.app->set_voice_limit(65);
  settle(t);
  t.device.refuse = 1;
  t.app->set_voice_limit(256);
  settle(t);
  CHECK(t.app->engine().max_voices() == 65 && t.app->voice_limit() == 65);
  CHECK(t.device.open && t.app->audio_ok());
  CHECK_MSG(t.app->message_text().find("65") != std::string::npos, "%s", t.app->message_text().c_str());
  CHECK(RateApp(settings_of(t).c_str()).app->engine().max_voices() == 65);
}

void test_voice_limit_lifts_the_synth_cap() {
  RateApp t;
  t.app->stop();
  t.device.voices = 32;
  t.device.synth_voices = 16;
  t.app = std::make_unique<twill::App>(t.device);
  t.app->start();
  twill::Project p = make_project(4, 4 * Q, 4 * Q);
  for (int i = 0; i < 4; ++i) {
    p.tracks[size_t(i)].voices = 8;
    p.clips[size_t(i)].notes.clear();
    for (int n = 0; n < 5; ++n) p.clips[size_t(i)].notes.push_back(note_at(0, uint8_t(40 + 5 * n + i), 4 * Q));
  }
  t.app->project() = p;
  t.frame();
  const auto sounding = [&] {
    settle(t);
    t.app->play_from(0);
    t.hear(0.3);
    const int voices = t.app->engine().active_voices();
    t.app->start_or_stop();
    t.hear(0.02);
    return voices;
  };
  CHECK(sounding() == 16);
  t.device.refuse = 1;
  t.app->set_voice_limit(64);
  settle(t);
  CHECK(sounding() == 16);
  t.app->set_voice_limit(32);
  CHECK(sounding() == 20);
  RateApp again;
  again.app->stop();
  again.device.voices = 32;
  again.device.synth_voices = 16;
  again.device.write_file("settings.txt", t.device.files.at("settings.txt"));
  again.app = std::make_unique<twill::App>(again.device);
  again.app->start();
  CHECK(again.app->engine().max_voices() == 32 && again.app->engine().max_synth_voices() == 0);
  t.row("Voice limit", twill::kA);
  CHECK(sounding() == 16);
}

void test_voice_limit_in_exports() {
  std::vector<std::vector<float>> exports;
  for (int limit : {1, 16, 65, 256}) {
    RateApp t;
    ring_in(t, ringing_song(36));
    t.app->set_voice_limit(limit);
    settle(t);
    t.app->play_from(0);
    const std::vector<float> heard = t.hear(2.2);
    std::vector<float> out = t.app->render_offline(t.app->project(), true);
    CHECK(out.size() > heard.size() && peak_between(heard, 48000, 0, 2) > 0.01f);
    out.resize(heard.size());
    CHECK_MSG(out == heard, "limit %d: the export isn't what plays", limit);
    for (const auto& other : exports) CHECK_MSG(out != other, "limit %d exports the same as a lower one", limit);
    exports.push_back(std::move(out));
  }
}

void test_voice_limit_ends_midi_notes() {
  RateApp t;
  twill::Track out = t.app->project().tracks[0];
  out.instrument = twill::InstrumentType::MidiOut;
  t.app->history().change_track(0, out);
  t.frame();
  t.app->engine().audition(0, 61, 20);
  t.hear(0.05);
  t.frame();
  const auto count = [&](int status) {
    return std::count_if(t.device.fake_midi.sent.begin(), t.device.fake_midi.sent.end(),
                         [&](const twill::MidiMessage& m) { return (m.status & 0xF0) == status && m.data1 == 61; });
  };
  CHECK(count(0x80) == 0);
  t.app->set_voice_limit(100);
  settle(t);
  CHECK(t.app->engine().max_voices() == 100);
  CHECK(count(0x90) == 1 && count(0x80) == 1);
}

void test_voices_full_follows_the_limit() {
  for (int limit : {23, 24}) {
    UiDriver ui;
    twill::Project& p = ui.app.project();
    for (twill::Track& track : p.tracks) track.arrangement.clear();
    for (int t = 0; t < 3; ++t) {
      p.tracks[size_t(t)].voices = 8;
      twill::Clip& clip = p.add_clip(t, 4 * Q);
      for (int i = 0; i < 8; ++i) clip.notes.push_back(note_at(0, uint8_t(48 + 3 * i), 4 * Q));
      p.tracks[size_t(t)].arrangement.push_back({0, clip.id, 0, 4 * Q});
    }
    ui.app.set_voice_limit(limit);
    ui.step(0);
    ui.app.start_or_stop();
    ui.audio = true;
    const int quiet = ui.app.transport_rect().w;
    for (int i = 0; i < 3; ++i) ui.step(0);
    CHECK_MSG((ui.app.transport_rect().w > quiet) == (limit == 23), "24 notes with room for %d", limit);
  }
}

void test_benchmark_engine_rate() {
  for (int rate : {24000, 32000}) {
    RateApp t;
    t.app->set_engine_rate(rate);
    t.app->open_benchmark();
    t.row("Live playback stress", twill::kA);
    CHECK(t.app->benchmarking());
    int blocks = 0;
    while (t.app->benchmarking() && blocks < 1000) {
      t.hear(1 / 48000.0);
      if (++blocks % 8 == 0) t.frame();
    }
    CHECK_MSG(blocks == int(8.192 * 48000 / 512), "%d Hz: %d blocks", rate, blocks);
    std::map<std::string, std::string> fields;
    for (const auto& file : t.device.files)
      if (file.first.find("benchmarks/run-") == 0) fields = benchmark_fields(std::string(file.second.begin(), file.second.end()));
    CHECK_MSG(fields["status"] == "complete", "%s", fields["status"].c_str());
    CHECK_MSG(fields["engine_hz"] == std::to_string(rate), "engine_hz=%s", fields["engine_hz"].c_str());
    CHECK(fields["output_hz"] == "48000");
    CHECK(std::fabs(std::atof(fields["audio_s"].c_str()) - 8.192) < 1e-6);
    CHECK(std::atoi(fields["renders"].c_str()) == blocks);
    CHECK(t.app->engine().sample_rate() == rate);
  }
}

// A card's samples read directly (AlsaCapture, on Linux handhelds): each format to float.
void test_alsa_formats() {
  float f[2];
  const uint8_t s16[] = {0x00, 0x40, 0x00, 0xC0};  // +0.5, -0.5
  twill::AlsaCapture::to_float(s16, 2, 2, false, f);
  CHECK(std::fabs(f[0] - 0.5f) < 1e-6f && std::fabs(f[1] + 0.5f) < 1e-6f);
  const uint8_t s24_3[] = {0x00, 0x00, 0x40, 0xFF, 0xFF, 0xFF};  // +0.5, the smallest below 0
  twill::AlsaCapture::to_float(s24_3, 2, 3, false, f);
  CHECK(std::fabs(f[0] - 0.5f) < 1e-6f && f[1] < 0 && f[1] > -1e-6f);
  const uint8_t s24[] = {0x00, 0x00, 0xC0, 0x00, 0x00, 0x00, 0x40, 0x00};  // -0.5, +0.5 (top byte unused)
  twill::AlsaCapture::to_float(s24, 2, 4, true, f);
  CHECK(std::fabs(f[0] + 0.5f) < 1e-6f && std::fabs(f[1] - 0.5f) < 1e-6f);
  const uint8_t s32[] = {0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x80};  // +0.5, -1
  twill::AlsaCapture::to_float(s32, 2, 4, false, f);
  CHECK(std::fabs(f[0] - 0.5f) < 1e-6f && f[1] == -1.0f);
}

void test_recorder() {
  twill::NullPlatform p;
  p.inputs = {"Test mic"};
  twill::Recorder r(p);
  std::string err;
  CHECK(r.open("", err));
  CHECK(r.state() == twill::Recorder::State::Ready);
  auto noise = [&](float seconds, float amp) {
    uint32_t seed = 7;
    for (int i = 0; i < int(seconds * 48000); ++i) {
      seed = seed * 1664525u + 1013904223u;
      p.capture_feed.push_back(amp * (float(seed >> 8) / float(1 << 23) - 1));
    }
  };
  auto hit = [&](float seconds) {  // a decaying 440 Hz tone
    for (int i = 0; i < int(seconds * 48000); ++i)
      p.capture_feed.push_back(0.5f * std::exp(-float(i) / 48000 * 6) * std::sin(float(i) * 2 * 3.14159265f * 440 / 48000));
  };
  noise(0.2f, 0.001f);
  r.tick();
  CHECK(r.level_db() < -50 && r.level_db() > -70);
  r.start(true);
  CHECK(r.state() == twill::Recorder::State::Listening);
  noise(0.3f, 0.001f);
  r.tick();
  CHECK(r.state() == twill::Recorder::State::Listening);
  hit(1.0f);
  noise(0.5f, 0.001f);
  r.tick();
  CHECK(r.state() == twill::Recorder::State::Recording);
  // The 50 ms kept from before the sound came first (it triggers a sample or two into the tone).
  CHECK(r.take().size() <= size_t(2400 + 48000 + 24000) && r.take().size() > size_t(2400 + 48000 + 24000 - 10));
  r.stop();
  CHECK(r.state() == twill::Recorder::State::Review);
  // Trimmed to 5 ms before the tone, and after it has died down into the noise.
  CHECK(r.keep_start() > 2400 - 240 - 30 && r.keep_start() <= 2400 - 240 + 30);
  CHECK(r.keep_end() > 2400 + 24000 && r.keep_end() < 2400 + 48000 + 2000);
  const std::vector<float> out = r.result();
  float peak = 0;
  for (float x : out) peak = std::max(peak, std::fabs(x));
  CHECK(std::fabs(peak - std::pow(10.0f, -1.0f / 20)) < 1e-3f);
  CHECK(std::fabs(out.back()) < 1e-6f);  // faded out
  const std::vector<uint8_t> wav = r.wav();
  CHECK(wav.size() == 44 + out.size() * 2 && wav[0] == 'R' && wav[22] == 1);  // mono
  std::string e2;
  auto decoded = twill::decode_sample(wav.data(), wav.size(), "take", e2);
  CHECK(decoded && decoded->frames == int(out.size()));

  // On A, at once; and it stops by itself at 30 s.
  r.cancel();
  r.start(false);
  CHECK(r.state() == twill::Recorder::State::Recording);
  noise(31, 0.01f);
  r.tick();
  CHECK(r.state() == twill::Recorder::State::Review);
  CHECK(r.take().size() == size_t(30 * 48000));

  // A stereo input: one channel, or the mix; and the gain.
  p.capture_info = twill::Platform::CaptureInfo{44100, 2};
  CHECK(r.open("Test mic", err));
  CHECK(r.rate() == 44100 && r.input_channels() == 2);
  r.channel = 1;
  r.gain_db = 6;
  r.start(false);
  for (int i = 0; i < 100; ++i) p.capture_feed.insert(p.capture_feed.end(), {0.1f, 0.2f});
  r.tick();
  CHECK(std::fabs(r.take().back() - 0.2f * std::pow(10.0f, 6.0f / 20)) < 1e-5f);
  r.channel = -1;
  r.gain_db = 0;
  p.capture_feed.insert(p.capture_feed.end(), {0.1f, 0.3f});
  r.tick();
  CHECK(std::fabs(r.take().back() - 0.2f) < 1e-6f);
  r.close();
  CHECK(p.capture_opened == "(closed)");
}

// The recorder in the sound view: Record opens it, A listens, a sound records, A stops, A keeps:
// saved in samples/Recorded and into the track, one undo step.
void test_ui_recorder() {
  UiDriver ui;
  ui.platform.inputs = {"Test mic", "USB Synth"};
  ui.app.show(twill::App::View::Instrument);
  ui.step(0);
  for (int i = 0; i < 3; ++i) ui.tap(twill::kRight);  // Kick: engine -> sampler
  CHECK(ui.app.project().tracks[0].instrument == twill::InstrumentType::Sampler);
  twill::InstrumentView& iv = ui.app.instrument();
  const int rec = iv.find_row("Record");
  CHECK(rec > 0);
  while (iv.selection() != rec) ui.tap(twill::kDown);
  const std::string before = ui.app.project().tracks[0].sampler.sample;
  ui.tap(twill::kA);
  CHECK(iv.recorder_open());
  CHECK(ui.platform.capture_opened == "");  // the default input
  twill::Recorder& r = *iv.recorder();

  // The input: the next one, remembered.
  CHECK(iv.find_row("Input") == 0);
  ui.tap(twill::kRight);
  CHECK(ui.platform.capture_opened == "Test mic");
  CHECK(ui.app.setting("rec.input") == "Test mic");
  ui.tap(twill::kDown);  // Channel: mono, nothing to change
  ui.tap(twill::kDown);  // Gain
  ui.tap(twill::kRight);
  CHECK(r.gain_db == 1 && ui.app.setting("rec.gain") == "1");
  std::vector<uint8_t> settings;
  CHECK(ui.platform.read_file("settings.txt", settings));
  CHECK(std::string(settings.begin(), settings.end()).find("rec.gain=1\n") != std::string::npos);
  ui.tap(twill::kLeft);
  // Monitoring: off to begin with; on (at the gain) and off again, remembered.
  ui.step(0);
  CHECK(!ui.platform.monitor_on);
  ui.tap(twill::kDown);  // Monitor
  CHECK(iv.find_row("Monitor") == iv.selection());
  ui.tap(twill::kRight);
  ui.step(0);
  CHECK(ui.platform.monitor_on && ui.app.setting("rec.monitor") == "on");
  CHECK(std::fabs(ui.platform.monitor_gain - 1.0f) < 1e-4f);
  ui.tap(twill::kRight);
  ui.step(0);
  CHECK(!ui.platform.monitor_on && ui.app.setting("rec.monitor") == "off");
  ui.tap(twill::kRight);  // on, for the take
  ui.step(0);
  CHECK(ui.platform.monitor_on);
  ui.tap(twill::kUp);

  ui.tap(twill::kA);  // listening
  CHECK(r.state() == twill::Recorder::State::Listening);
  for (int i = 0; i < 4800; ++i) ui.platform.capture_feed.push_back(0.0005f);
  ui.step(0);
  CHECK(r.state() == twill::Recorder::State::Listening);
  for (int i = 0; i < 24000; ++i)
    ui.platform.capture_feed.push_back(0.6f * std::exp(-float(i) / 4800) * std::sin(float(i) * 0.06f));
  ui.step(0);
  CHECK(r.state() == twill::Recorder::State::Recording);
  for (int i = 0; i < 4800; ++i) ui.platform.capture_feed.push_back(0.0005f);
  ui.step(0);
  ui.tap(twill::kA);  // stop
  CHECK(r.state() == twill::Recorder::State::Review);
  ui.step(0);
  CHECK(!ui.platform.monitor_on);  // not over the take's playback
  ui.tap(twill::kA);  // keep
  CHECK(!iv.recorder_open());
  CHECK(ui.platform.capture_opened == "(closed)");
  const std::string path = "samples/Recorded/Kick rec 1.wav";
  CHECK(ui.platform.files.count(path) == 1);
  CHECK(ui.app.project().tracks[0].sampler.sample == path);
  ui.app.history().undo();
  CHECK(ui.app.project().tracks[0].sampler.sample == before);

  // Again: the next name; leaving the view puts it away.
  ui.tap(twill::kA);
  CHECK(iv.recorder_open());
  CHECK(ui.platform.capture_opened == "Test mic");  // remembered
  ui.app.show(twill::App::View::Mixer);
  ui.step(0);
  CHECK(!iv.recorder_open() && ui.platform.capture_opened == "(closed)");
}

// An input that won't open (on a handheld, one the sound system holds): the recorder opens the
// default instead and forgets it, and choosing inputs passes over it.
void test_ui_recorder_bad_input() {
  UiDriver ui;
  ui.platform.inputs = {"Held codec", "USB Synth"};
  ui.platform.refuse = "Held codec";
  ui.app.set_setting("rec.input", "Held codec");
  ui.app.show(twill::App::View::Instrument);
  ui.step(0);
  for (int i = 0; i < 3; ++i) ui.tap(twill::kRight);  // Kick: engine -> sampler
  twill::InstrumentView& iv = ui.app.instrument();
  const int rec = iv.find_row("Record");
  CHECK(rec > 0);
  while (iv.selection() != rec) ui.tap(twill::kDown);
  ui.tap(twill::kA);
  CHECK(iv.recorder_open());
  CHECK(ui.platform.capture_opened == "");
  CHECK(ui.app.setting("rec.input").empty());
  ui.tap(twill::kRight);  // past the one that won't open
  CHECK(iv.recorder_open());
  CHECK(ui.platform.capture_opened == "USB Synth");
  CHECK(ui.app.setting("rec.input") == "USB Synth");
  ui.tap(twill::kLeft);  // back past it again, to the default
  CHECK(ui.platform.capture_opened == "");
  ui.tap(twill::kLeft);
  CHECK(ui.platform.capture_opened == "USB Synth");
}

// A handheld whose own inputs are all held by its sound system lists none, and still records
// through the default.
void test_ui_recorder_default_only() {
  UiDriver ui;
  ui.platform.default_input = true;
  ui.app.set_setting("rec.input", "Held codec");  // remembered, not listed now
  ui.app.show(twill::App::View::Instrument);
  ui.step(0);
  for (int i = 0; i < 3; ++i) ui.tap(twill::kRight);  // Kick: engine -> sampler
  twill::InstrumentView& iv = ui.app.instrument();
  const int rec = iv.find_row("Record");
  CHECK(rec > 0);
  while (iv.selection() != rec) ui.tap(twill::kDown);
  ui.tap(twill::kA);
  CHECK(iv.recorder_open());
  CHECK(ui.platform.capture_opened == "");
  CHECK(iv.find_row("Input") == 0);
  ui.tap(twill::kRight);  // nothing else to choose
  CHECK(ui.platform.capture_opened == "");
  CHECK(iv.recorder_open());
}

// A USB synth is often a MIDI input as well: while the recorder is open its keys don't play the
// track (only the synth being sampled), and once it's closed they do again.
void test_ui_recorder_midi_hushed() {
  UiDriver ui;
  ui.audio = true;
  ui.platform.inputs = {"USB Synth"};
  twill::Track t = ui.app.project().tracks[0];
  t.instrument = twill::InstrumentType::Sampler;
  t.sampler.sample = "samples/Factory/36 Kick.wav";
  ui.app.history().change_track(0, t);
  for (int i = 0; i < 5; ++i) ui.step(0);
  ui.app.show(twill::App::View::Instrument);
  ui.step(0);
  twill::InstrumentView& iv = ui.app.instrument();
  const int rec = iv.find_row("Record");
  CHECK(rec > 0);
  while (iv.selection() != rec) ui.tap(twill::kDown);
  ui.tap(twill::kA);
  CHECK(iv.recorder_open());
  auto& midi = ui.platform.fake_midi.in;
  midi.push_back(twill::MidiMessage{0x90, 60, 100});
  for (int i = 0; i < 4; ++i) ui.step(16);
  CHECK(ui.app.engine().active_voices() == 0);
  midi.push_back(twill::MidiMessage{0x80, 60, 0});
  ui.step(16);
  ui.app.show(twill::App::View::Mixer);  // puts the recorder away
  ui.step(0);
  CHECK(!iv.recorder_open());
  midi.push_back(twill::MidiMessage{0x90, 60, 100});
  for (int i = 0; i < 4; ++i) ui.step(16);
  CHECK(ui.app.engine().active_voices() > 0);
}

// No output device: the screen says so at the start, and again at Start, which then doesn't
// "play" a song whose clock (the audio) never runs.
void test_ui_no_sound_said() {
  UiDriver ui(true);
  CHECK(!ui.app.audio_ok());
  CHECK(ui.app.message_text() == twill::App::kNoSoundMessage);
  ui.app.message("something else");
  ui.tap(twill::kStart);
  CHECK(!ui.app.engine().playing());
  CHECK(ui.app.message_text() == twill::App::kNoSoundMessage);
  UiDriver fine;
  CHECK(fine.app.audio_ok() && fine.app.message_text() != twill::App::kNoSoundMessage);
}

// A default with nothing to record from (sndstation on the Brick Pro: ALSA's default is the
// built-in codec, which has no capture device): the recorder opens the first input that works.
void test_ui_recorder_default_fails() {
  UiDriver ui;
  ui.platform.inputs = {"Felucca"};
  ui.platform.refuse = "";  // the default
  ui.app.show(twill::App::View::Instrument);
  ui.step(0);
  for (int i = 0; i < 3; ++i) ui.tap(twill::kRight);  // Kick: engine -> sampler
  twill::InstrumentView& iv = ui.app.instrument();
  const int rec = iv.find_row("Record");
  while (iv.selection() != rec) ui.tap(twill::kDown);
  ui.tap(twill::kA);
  CHECK(iv.recorder_open());
  CHECK(ui.platform.capture_opened == "Felucca");
  CHECK(ui.app.setting("rec.input") == "Felucca");
  ui.tap(twill::kRight);  // the default won't open: still the Felucca
  CHECK(iv.recorder_open() && ui.platform.capture_opened == "Felucca");
}

// The recorder with the pointer: the picture is one big button (record, stop), and the rows act
// as the settings do: Keep, pressed when selected.
void test_ui_recorder_pointer() {
  UiDriver ui;
  ui.platform.inputs = {"Test mic"};
  ui.app.set_setting("rec.start", "press");
  ui.app.show(twill::App::View::Instrument);
  ui.step(0);
  for (int i = 0; i < 3; ++i) ui.tap(twill::kRight);
  twill::InstrumentView& iv = ui.app.instrument();
  const int rec = iv.find_row("Record");
  ui.click(iv.row_rect(rec));
  ui.pause();
  ui.click(iv.row_rect(rec));
  CHECK(iv.recorder_open());
  ui.pause();
  ui.click(iv.picture_rect());
  CHECK(iv.recorder()->state() == twill::Recorder::State::Recording);
  for (int i = 0; i < 9600; ++i) ui.platform.capture_feed.push_back(0.3f * std::sin(float(i) * 0.05f));
  ui.step(0);
  ui.pause();
  ui.click(iv.picture_rect());
  CHECK(iv.recorder()->state() == twill::Recorder::State::Review);
  const int keep = iv.find_row("Keep");
  CHECK(keep > 0);
  ui.pause();
  ui.click(iv.row_rect(keep));
  ui.pause();
  ui.click(iv.row_rect(keep));
  CHECK(!iv.recorder_open());
  CHECK(ui.app.project().tracks[0].sampler.sample == "samples/Recorded/Kick rec 1.wav");
}

// The speakers card: recording from a mic while the song plays asks once; B stops the song.
void test_ui_recorder_speakers() {
  UiDriver ui;
  ui.audio = true;
  ui.platform.inputs = {"Built-in Microphone"};
  ui.app.show(twill::App::View::Instrument);
  ui.step(0);
  for (int i = 0; i < 3; ++i) ui.tap(twill::kRight);
  twill::InstrumentView& iv = ui.app.instrument();
  const int rec = iv.find_row("Record");
  while (iv.selection() != rec) ui.tap(twill::kDown);
  ui.tap(twill::kA);
  CHECK(iv.recorder_open());
  ui.tap(twill::kStart);
  ui.step(0);
  CHECK(ui.app.engine().playing());
  while (iv.selection() != 5) ui.tap(twill::kDown);  // the Record row
  ui.tap(twill::kA);
  CHECK(iv.recorder_warning());
  CHECK(iv.recorder()->state() == twill::Recorder::State::Ready);
  ui.tap(twill::kB);
  ui.step(0);
  CHECK(!iv.recorder_warning() && !ui.app.engine().playing());
  CHECK(iv.recorder()->state() == twill::Recorder::State::Listening);
  ui.tap(twill::kB);  // cancel
  ui.tap(twill::kStart);
  ui.step(0);
  ui.tap(twill::kA);  // once only: straight to listening
  CHECK(!iv.recorder_warning() && iv.recorder()->state() == twill::Recorder::State::Listening);
}

void test_ui_inspector_scrolls() {
  UiDriver ui;
  ui.tap(twill::kLeft);  // Kick's header
  ui.tap(twill::kX);     // its settings: more fields than fit at 1024 x 768
  CHECK(ui.app.inspector_open());
  CHECK(ui.app.inspector_scroll() == 0);
  ui.tap(twill::kUp);    // Name, the first field
  ui.tap(twill::kUp);    // wraps to the last field, which scrolls into view
  CHECK(ui.app.inspector_scroll() > 0);
  ui.tap(twill::kDown);  // back to the first
  CHECK(ui.app.inspector_scroll() == 0);
}

void test_ui_mixer() {
  UiDriver ui;
  ui.tap(twill::kLeft, twill::kSelect);  // arrangement -> mixer
  CHECK(ui.app.view() == twill::App::View::Mixer);
  for (int i = 0; i < 4; ++i) ui.tap(twill::kDown);  // Kick's reverb send
  ui.step(twill::kA);
  ui.step(twill::kA | twill::kUp);
  ui.step(twill::kA);
  ui.step(twill::kA | twill::kUp);
  ui.step(0);
  CHECK(ui.app.project().tracks[0].send_reverb > 0.03f);
  ui.tap(twill::kB);  // reset
  CHECK(ui.app.project().tracks[0].send_reverb == 0);
  ui.tap(twill::kDown);
  ui.tap(twill::kA);  // mute
  CHECK(ui.app.project().tracks[0].mute);
  // The master strip's EQ, then the effects panel.
  ui.tap(twill::kLeft);  // wraps to the master strip; the cursor lands on its last row, EQ high
  ui.tap(twill::kUp, twill::kA);
  CHECK(ui.app.project().mix.eq_high > 0);
  ui.tap(twill::kX);
  CHECK(ui.app.inspector_open());
}

void test_ui_project_files() {
  UiDriver ui;
  ui.tap(twill::kDown);  // Snare row, bar 1 empty
  ui.tap(twill::kX);     // settings panel
  CHECK(ui.go_to_row("Name"));
  // Rename: the first letter "D" of "Demo" up by one, to "E".
  ui.tap(twill::kA);
  for (int i = 0; i < 4; ++i) ui.tap(twill::kLeft);
  ui.tap(twill::kUp);
  ui.tap(twill::kA);
  CHECK(ui.app.project().name == "Eemo");
  // Save.
  ui.tap(twill::kX);
  CHECK(ui.go_to_row("Save"));
  ui.tap(twill::kA);
  CHECK(ui.platform.files.count("projects/Eemo.twill") == 1);
  CHECK(!ui.app.has_unsaved_changes());
  const twill::Project saved = ui.app.project();

  // Change something, then New: the first press only warns.
  ui.app.history().set_tempo(150);
  CHECK(ui.app.has_unsaved_changes());
  CHECK(ui.go_to_row("New project"));
  ui.tap(twill::kA);
  CHECK(ui.app.project().tempo == 150);
  ui.tap(twill::kA);  // second press: discard and start anew
  // A made-up two-word name.
  const std::string fresh = ui.app.project().name;
  CHECK_MSG(fresh.find(' ') != std::string::npos && fresh != "Untitled" && ui.app.project().clips.empty(),
            "new project \"%s\"", fresh.c_str());

  // Load the saved one back.
  CHECK(ui.app.load_project_file("Eemo"));
  CHECK(ui.app.project() == saved);
  CHECK(!ui.app.history().can_undo());

  // Render: the song (8 bars at 112 BPM) plus 3 s of tail.
  CHECK(ui.app.render_song_to_wav());
  auto it = ui.platform.files.find("renders/Eemo.wav");
  CHECK(it != ui.platform.files.end());
  if (it != ui.platform.files.end()) {
    const double seconds = (it->second.size() - 44) / 4.0 / 48000;
    CHECK_MSG(std::fabs(seconds - (32 * 60.0 / 112 + 3)) < 0.01, "render is %.2f s", seconds);
  }

  // Stems: one 32-bit float WAV per track that plays, all as long as the song's render. A muted
  // track has none.
  auto& tracks = ui.app.project().tracks;
  tracks[1].mute = true;
  int expected = 0;
  for (const twill::Track& t : tracks) expected += !t.mute && !t.arrangement.empty();
  CHECK(ui.app.render_stems() == expected);
  int found = 0;
  for (const auto& f : ui.platform.files) {
    if (f.first.rfind("renders/Eemo stems/", 0) != 0) continue;
    ++found;
    const std::vector<uint8_t>& b = f.second;
    CHECK(b.size() > 58 && b[20] == 3 && b[34] == 32);  // IEEE float, 32 bits
    const double seconds = (b.size() - 58) / 8.0 / 48000;
    CHECK_MSG(std::fabs(seconds - (32 * 60.0 / 112 + 3)) < 0.01, "stem %s is %.2f s", f.first.c_str(), seconds);
  }
  CHECK(found == expected && expected > 0);
  CHECK(ui.platform.files.count("renders/Eemo stems/01 " + tracks[0].name + ".wav") == 1);
  CHECK(ui.platform.files.count("renders/Eemo stems/02 " + tracks[1].name + ".wav") == 0);
}

// Render to WAV and Render stems ask first, stop playback, show progress, and B cancels.
void test_ui_render_dialogs() {
  UiDriver ui;
  ui.audio = true;
  ui.platform.read_step_us = 1000;  // a render works for 25 ms a frame, so it takes many frames
  ui.tap(twill::kStart);
  CHECK(ui.app.engine().playing());
  ui.tap(twill::kMenu);
  CHECK(ui.go_to_row("Render to WAV"));
  ui.tap(twill::kA);
  // Asked first: nothing rendered, still playing.
  CHECK(ui.app.render_dialog_open() && !ui.app.rendering());
  CHECK(ui.app.engine().playing());
  CHECK(ui.platform.files.count("renders/" + ui.app.project().name + ".wav") == 0);
  // B backs out.
  ui.tap(twill::kB);
  CHECK(!ui.app.render_dialog_open() && ui.app.engine().playing());
  CHECK(ui.app.inspector_open());  // B closed the dialog, not the menu
  // A second time, A goes ahead: playback stops, the bar is up, and Start doesn't restart it.
  ui.tap(twill::kA);
  ui.tap(twill::kA);
  CHECK(ui.app.rendering() && !ui.app.engine().playing());
  // Some frames in, the bar has moved but the file isn't written; B cancels.
  for (int i = 0; i < 5; ++i) ui.step(0);
  CHECK(ui.app.rendering() && ui.app.render_percent() > 0 && ui.app.render_percent() < 100);
  ui.tap(twill::kB);
  CHECK(!ui.app.render_dialog_open());
  CHECK(ui.app.message_text() == "Render cancelled");
  CHECK(ui.platform.files.count("renders/" + ui.app.project().name + ".wav") == 0);
  // Left to run: the file, the dialog gone, nothing playing.
  ui.tap(twill::kA);
  ui.tap(twill::kA);
  CHECK(ui.app.rendering());
  ui.tap(twill::kStart);  // the render has the buttons
  CHECK(!ui.app.engine().playing());
  for (int i = 0; i < 2000 && ui.app.render_dialog_open(); ++i) ui.step(0);
  CHECK(!ui.app.render_dialog_open() && !ui.app.engine().playing());
  CHECK(ui.platform.files.count("renders/" + ui.app.project().name + ".wav") == 1);
  CHECK(ui.app.message_text().rfind("Saved renders/", 0) == 0);
  // Stems: the same, and the progress reaches the end.
  CHECK(ui.go_to_row("Render stems"));
  ui.tap(twill::kA);
  CHECK(ui.app.render_dialog_open() && !ui.app.rendering());
  ui.tap(twill::kA);
  CHECK(ui.app.rendering() && ui.app.render_percent() == 0);
  int last = 0;
  for (int i = 0; i < 2000 && ui.app.render_dialog_open(); ++i) {
    ui.step(0);
    CHECK(!ui.app.rendering() || ui.app.render_percent() >= last);  // never goes back
    last = ui.app.rendering() ? ui.app.render_percent() : last;
  }
  CHECK(last > 50);
  CHECK(!ui.app.render_dialog_open());
  CHECK(ui.app.message_text().find(" stems to renders/") != std::string::npos);
  int stems = 0;
  for (const auto& f : ui.platform.files) stems += f.first.find(" stems/") != std::string::npos;
  CHECK(stems > 0);
}

void test_ui_midi_record_and_clock() {
  UiDriver ui;
  ui.audio = true;
  ui.app.project().midi_clock = twill::MidiClock::Send;
  ui.tap(twill::kRight, twill::kSelect);  // roll: the Kick clip, one bar, placed for 8 bars
  ui.app.toggle_recording();              // arm recording (the settings panel's "Record from MIDI")
  ui.tap(twill::kStart);               // play (looping the clip's placement)
  // About half a second in (beat 2 at 112 BPM is 0.54 s), play a note for about a quarter second.
  for (int i = 0; i < 33; ++i) ui.step(0);
  ui.platform.fake_midi.in.push_back(twill::MidiMessage{0x90, 72, 100});
  for (int i = 0; i < 16; ++i) ui.step(0);
  ui.platform.fake_midi.in.push_back(twill::MidiMessage{0x80, 72, 0});
  ui.step(0);
  const twill::Note* rec = nullptr;
  for (const twill::Note& n : ui.clip().notes)
    if (n.pitch == 72) rec = &n;
  CHECK(rec != nullptr);
  if (rec) {
    CHECK_MSG(rec->start == Q, "recorded at %d (beat 2 is %d)", rec->start, Q);  // snapped to 1/16
    CHECK_MSG(rec->length >= Q / 4 && rec->length <= Q, "length %d", rec->length);
  }
  // Clock out: a start, then 24 clocks a beat.
  const auto& sent = ui.platform.fake_midi.sent;
  CHECK(!sent.empty() && sent[0].status == 0xFA);
  const long clocks = std::count_if(sent.begin(), sent.end(), [](const twill::MidiMessage& m) { return m.status == 0xF8; });
  const double beats = 50 * 0.016 * 112 / 60.0;
  CHECK_MSG(std::fabs(clocks - beats * 24) < 6, "%ld clocks for %.2f beats", clocks, beats);
}

// Following an external clock at 100 BPM (the demo song is at 112): start waits for the first
// pulse, the engine settles in step with the master, and stop stops it.
void test_ui_follow_midi_clock() {
  UiDriver ui;
  ui.audio = true;
  ui.app.project().midi_clock = twill::MidiClock::Follow;
  auto& in = ui.platform.fake_midi.in;
  const int64_t pulse_us = 25000;  // 100 BPM
  int64_t next = int64_t(ui.platform.micros()) + 100000;
  auto run_until = [&](int64_t t) {
    while (int64_t(ui.platform.micros()) < t) {
      while (next <= int64_t(ui.platform.micros())) {
        twill::MidiMessage clock{0xF8, 0, 0};
        clock.time_us = next;
        in.push_back(clock);
        next += pulse_us;
      }
      ui.step(0);
    }
  };
  run_until(next + 300000);  // clock while stopped: the tempo, but no playing
  CHECK(!ui.app.engine().playing());
  twill::MidiMessage start{0xFA, 0, 0};
  start.time_us = next - 1000;
  in.push_back(start);
  const int64_t first = next;  // the master's beat 0
  run_until(first + 4000000);  // four seconds
  CHECK(ui.app.engine().playing());
  // As heard (after the output latency), the engine's beats match the master's within ~10 ms.
  const double latency_beats = (2 * 256 + twill::Engine::kOutputDelay) / 48000.0 * 100 / 60;
  const double master = double(int64_t(ui.platform.micros()) - first) / pulse_us / 24;
  const double engine = ui.app.engine().elapsed_ticks() / Q - latency_beats;
  CHECK_MSG(std::fabs(engine - master) < 0.02, "engine at %.3f beats, master at %.3f", engine, master);
  twill::MidiMessage stop{0xFC, 0, 0};
  stop.time_us = int64_t(ui.platform.micros());
  in.push_back(stop);
  ui.step(0);
  ui.step(0);
  CHECK(!ui.app.engine().playing());
  // Off again: back to the project's tempo.
  ui.app.project().midi_clock = twill::MidiClock::Off;
  ui.step(0);
}

void test_ui_autosave_and_reload() {
  UiDriver ui;
  ui.tap(twill::kRight, twill::kSelect);
  ui.tap(twill::kRight);
  ui.tap(twill::kA);
  for (int i = 0; i < 200; ++i) ui.step(0);  // a few seconds pass
  CHECK(ui.platform.files.count(twill::App::kAutosaveName) == 1);

  twill::App second(ui.platform);  // a new launch, same files
  second.start();
  CHECK(second.project() == ui.app.project());
  second.stop();
}

// While the song plays nothing is saved (card access is heard on some handhelds); it is once it stops.
void test_ui_autosave_waits_for_stop() {
  UiDriver ui;
  ui.audio = true;
  ui.tap(twill::kStart);
  ui.step(0);
  CHECK(ui.app.engine().playing());
  ui.tap(twill::kRight, twill::kSelect);
  ui.tap(twill::kRight);
  ui.tap(twill::kA);
  for (int i = 0; i < 200; ++i) ui.step(0);  // a few seconds pass
  const std::vector<uint8_t> edited = twill::save_project(ui.app.project());
  std::vector<uint8_t> saved;
  CHECK(ui.platform.read_file(twill::App::kAutosaveName, saved) && saved != edited);
  CHECK(ui.app.engine().playing());
  ui.tap(twill::kStart);  // stop
  ui.step(0);
  CHECK(!ui.app.engine().playing());
  CHECK(ui.platform.read_file(twill::App::kAutosaveName, saved) && saved == edited);
}

// A screenshot on request: the request file is taken, and the frame saved as a BMP the canvas's
// size, the next one under a new number.
void test_ui_screenshot_on_request() {
  UiDriver ui;
  ui.platform.write_file(twill::App::kScreenshotRequest, {});
  for (int i = 0; i < 40; ++i) ui.step(0);  // over half a second
  std::vector<uint8_t> bmp;
  CHECK(ui.platform.read_file("screenshots/screen-1.bmp", bmp));
  std::vector<uint8_t> left;
  CHECK(!ui.platform.read_file(twill::App::kScreenshotRequest, left));
  CHECK(bmp.size() == 54 + size_t(1024 * 3) * 768 && bmp[0] == 'B' && bmp[1] == 'M');
  CHECK(bmp == twill::App::encode_bmp(ui.canvas));
  ui.platform.write_file(twill::App::kScreenshotRequest, {});
  for (int i = 0; i < 40; ++i) ui.step(0);
  CHECK(ui.platform.read_file("screenshots/screen-2.bmp", bmp));
}

// Where Menu is for quitting (sndstation), it opens the quit menu over any view, cursor on Back:
// Up/Down choose, A does it, B or Menu closes it; Select + X still opens the screen's settings.
void test_ui_quit_menu() {
  UiDriver ui;
  ui.platform.menu_is_for_quitting = true;
  ui.tap(twill::kMenu);
  CHECK(ui.app.quit_menu_open() && !ui.app.inspector_open());
  CHECK((ui.app.quit_menu_items() == std::vector<std::string>{"Back to Twill", "Sleep", "Quit Twill"}));
  ui.tap(twill::kA);  // Back to Twill: closed
  CHECK(!ui.app.quit_menu_open() && !ui.app.inspector_open());
  ui.tap(twill::kMenu);
  const size_t placed = ui.app.project().tracks[0].arrangement.size();
  ui.tap(twill::kB);  // closes it, and its release deletes nothing
  CHECK(!ui.app.quit_menu_open() && !ui.app.inspector_open());
  CHECK(ui.app.project().tracks[0].arrangement.size() == placed);
  ui.tap(twill::kMenu);
  ui.tap(twill::kMenu);
  CHECK(!ui.app.quit_menu_open() && !ui.app.inspector_open());
  // The arrangement's settings (the main menu) are on Select + X alone.
  ui.tap(twill::kX, twill::kSelect);
  CHECK(ui.app.inspector_title() == "Main menu");
  ui.tap(twill::kMenu);  // over a panel too
  CHECK(ui.app.quit_menu_open());
  ui.tap(twill::kDown);
  ui.tap(twill::kA);  // Sleep: the song is saved first
  CHECK(ui.platform.sleeps == 1 && !ui.app.quit_menu_open());
  ui.tap(twill::kMenu);
  ui.tap(twill::kUp);  // round to the last: Quit Twill
  ui.platform.set_held(twill::kA);
  ui.platform.advance_ms(16);
  twill::InputState in;
  ui.platform.poll_input(in);
  CHECK(!ui.app.frame(in, ui.canvas));  // Quit Twill
}

// The main menu's Quit Twill quits on a second press; Select + Start quits only where nothing
// outside the app watches for it, in whichever order they're pressed.
void test_ui_quitting() {
  auto frame = [](UiDriver& ui, uint32_t held) {
    ui.platform.set_held(held);
    ui.platform.advance_ms(16);
    twill::InputState in;
    ui.platform.poll_input(in);
    return ui.app.frame(in, ui.canvas);
  };
  {
    UiDriver ui;
    ui.tap(twill::kMenu);
    CHECK(ui.go_to_row("Quit Twill"));
    CHECK(frame(ui, twill::kA));  // asks
    CHECK(frame(ui, 0));
    CHECK(!frame(ui, twill::kA));
  }
  {
    UiDriver ui;
    CHECK(frame(ui, twill::kSelect));
    CHECK(frame(ui, twill::kSelect | twill::kStart));  // PortMaster's helper's, not the app's
  }
  for (uint32_t first : {twill::kSelect, twill::kStart}) {
    UiDriver ui;
    ui.platform.quits_on_select_start = true;
    CHECK(frame(ui, first));
    CHECK(!frame(ui, twill::kSelect | twill::kStart));
  }
}

#if TWILL_PLUGINS
// --- Plugin tracks (TWILL_PLUGINS: sndstation builds) --------------------------------------------

// A plugin that plays 0.5 while any note is held, and keeps every note it was given, by the sample
// it was meant for: process() call k plays the plugin block gathered before it, k - 1.
struct FakePlugin : twill::PluginInstance {
  struct Ev {
    uint64_t at;
    uint8_t pitch, velocity;
  };
  std::vector<Ev> evs;
  uint64_t calls = 0;
  int held = 0;
  std::vector<uint8_t> state = {1, 2, 3};
  std::string name() const override { return "fake"; }
  void process(const twill::PluginEvent* e, int n, float* l, float* r, int frames) override {
    for (int i = 0; i < n; ++i) {
      evs.push_back(Ev{(calls - 1) * uint64_t(frames) + e[i].time, e[i].pitch, e[i].velocity});
      held += e[i].velocity ? 1 : -1;
    }
    for (int i = 0; i < frames; ++i) l[i] = r[i] = held > 0 ? 0.5f : 0.0f;
    ++calls;
  }
  bool save_state(std::vector<uint8_t>& out) override { out = state; return true; }
  bool load_state(const std::vector<uint8_t>& in) override { state = in; return true; }
  std::vector<Param> params() override { return {}; }
  std::string param_text(uint32_t, double) override { return ""; }
  void set_param(uint32_t, double) override {}
};

twill::Project plugin_project() {
  twill::Project p = make_project(1);
  p.tracks[0].instrument = twill::InstrumentType::Plugin;
  p.tracks[0].plugin = twill::PluginSettings{"org.example.fake", "/x/fake.clap", "Fake", 1, {9}};
  twill::Clip& c = p.clips[0];
  c.notes.push_back(note_at(0, 60, Q / 2));
  c.notes.push_back(note_at(Q, 64, Q / 2));
  return p;
}

std::vector<float> render_plugin(const twill::Project& p, FakePlugin& fake, float seconds, twill::Engine& e) {
  e.set_master_bypass(true);  // the track's own output, to the sample
  e.submit(twill::build_snapshot(p, 16, 1, nullptr, nullptr, [&fake](const twill::Track&) { return &fake; }));
  e.play();
  std::vector<float> out(size_t(seconds * kRate) * 2);
  for (size_t pos = 0; pos < out.size() / 2; pos += 256) e.render(&out[pos * 2], int(std::min<size_t>(256, out.size() / 2 - pos)));
  return out;
}

// Each note reaches the plugin timed within its block, at the sample the scheduler starts it (a
// sub-block's precision, as every instrument), and its end the same; its sound comes out one plugin
// block later, at the track's level.
void test_plugin_track_plays() {
  FakePlugin fake;
  twill::Engine e(16);
  const std::vector<float> out = render_plugin(plugin_project(), fake, 1.0f, e);
  CHECK(fake.calls > 0);
  CHECK_MSG(fake.evs.size() == 4, "%zu events", fake.evs.size());
  if (fake.evs.size() == 4) {
    const double q = 0.5 * kRate;  // a quarter at 120
    CHECK(fake.evs[0].pitch == 60 && fake.evs[0].velocity > 0 && near_exact(fake.evs[0].at, 0));
    CHECK(fake.evs[1].pitch == 60 && fake.evs[1].velocity == 0 && fake.evs[1].at <= uint64_t(q / 2) + 1 &&
          fake.evs[1].at + twill::Engine::kSubBlock >= uint64_t(q / 2));
    CHECK(fake.evs[2].pitch == 64 && fake.evs[2].velocity > 0 && near_exact(fake.evs[2].at, q));
    CHECK(fake.evs[3].pitch == 64 && fake.evs[3].velocity == 0);
  }
  const int block = twill::Engine::kPluginBlock;
  CHECK(out[size_t(2 * (block / 2))] == 0.0f);                       // nothing before its first block
  CHECK(std::fabs(out[size_t(2 * (block + 10))] - 0.5f * 0.8f) < 1e-6f);  // then the plugin, at the level
  CHECK(std::fabs(out[size_t(2 * (block + 10)) + 1] - 0.5f * 0.8f) < 1e-6f);
}

// With helpers, plugins play on one of them alongside the voices, and so sound one plugin block
// later: the same notes, the same sound, kPluginBlock frames on.
void test_plugin_on_a_helper() {
  FakePlugin alone_fake, helped_fake;
  twill::Engine alone(16), helped(16);
  helped.start_workers(3);
  const std::vector<float> a = render_plugin(plugin_project(), alone_fake, 1.0f, alone);
  const std::vector<float> h = render_plugin(plugin_project(), helped_fake, 1.0f, helped);
  CHECK_MSG(helped_fake.evs.size() == alone_fake.evs.size(), "%zu events vs %zu", helped_fake.evs.size(),
            alone_fake.evs.size());
  for (size_t i = 0; i < std::min(helped_fake.evs.size(), alone_fake.evs.size()); ++i)
    CHECK(helped_fake.evs[i].at == alone_fake.evs[i].at && helped_fake.evs[i].pitch == alone_fake.evs[i].pitch);
  const size_t shift = 2 * size_t(twill::Engine::kPluginBlock);
  size_t diff = 0;
  for (size_t i = 0; i + shift < h.size(); ++i) diff += h[i + shift] != a[i];
  for (size_t i = 0; i < shift; ++i) diff += h[i] != 0.0f;
  CHECK_MSG(diff == 0, "%zu samples differ from playing on the audio thread, a block later", diff);
}

// A note played live reaches it; Stop lets go of every note it holds.
void test_plugin_live_and_stop() {
  FakePlugin fake;
  twill::Engine e(16);
  twill::Project p = plugin_project();
  p.clips[0].notes.clear();
  render_plugin(p, fake, 0.05f, e);
  e.live_note(0, 70, 100);
  std::vector<float> buf(512);
  for (int i = 0; i < 4; ++i) e.render(buf.data(), 256);
  CHECK(fake.held == 1);
  e.stop();
  for (int i = 0; i < 4; ++i) e.render(buf.data(), 256);
  CHECK(fake.held == 0);
  CHECK(!fake.evs.empty() && fake.evs.back().pitch == 70 && fake.evs.back().velocity == 0);
}

// The plugin, its slot and its state are kept in the file (a PLUG chunk), and read back.
void test_plugin_file_round_trip() {
  twill::Project p = plugin_project();
  p.tracks[0].plugin.state = {0, 255, 7, 42};
  twill::Project back;
  std::string err;
  const std::vector<uint8_t> bytes = twill::save_project(p);
  CHECK(twill::load_project(bytes.data(), bytes.size(), back, err));
  CHECK(back.tracks.size() == 1 && back.tracks[0].instrument == twill::InstrumentType::Plugin);
  CHECK(back.tracks[0].plugin == p.tracks[0].plugin);
  CHECK(back.tracks[0].plugin.state == p.tracks[0].plugin.state);
}

// A plugin track moved keeps its plugin, and what the plugin holds: nothing is cut off or repeated.
void test_plugin_moves_with_its_track() {
  FakePlugin fake;
  twill::Engine e(16);
  twill::Project p = plugin_project();
  p.clips[0].notes.clear();
  render_plugin(p, fake, 0.05f, e);
  e.live_note(0, 50, 100);
  std::vector<float> buf(512);
  for (int i = 0; i < 4; ++i) e.render(buf.data(), 256);
  twill::Project moved = p;  // the same plugin, now on track 2
  twill::Track other;
  moved.tracks.insert(moved.tracks.begin(), other);
  e.submit(twill::build_snapshot(moved, 16, 2, nullptr, nullptr,
                                 [&fake](const twill::Track& t) -> twill::PluginInstance* {
                                   return t.instrument == twill::InstrumentType::Plugin ? &fake : nullptr;
                                 }));
  for (int i = 0; i < 4; ++i) e.render(buf.data(), 256);
  CHECK(fake.held == 1);
  e.stop();
  for (int i = 0; i < 4; ++i) e.render(buf.data(), 256);
  CHECK(fake.held == 0);  // let go of on its new track
}

// A plugin with a screen of its own: it draws one colour, keeps the buttons it was given, and asks
// to close when told to.
struct ScreenPlugin : FakePlugin {
  bool open = false, want_quit = false;
  int opened = 0, closed = 0;
  uint32_t held = 0;
  std::vector<uint32_t> seen;  // each change of the buttons it was given
  bool has_screen() override { return true; }
  bool open_screen(int max_w, int max_h, int& w, int& h) override {
    w = std::min(max_w, 320);
    h = std::min(max_h, 200);
    open = true;
    ++opened;
    return true;
  }
  bool screen_frame(uint32_t b, uint32_t* px, int stride, bool& quit) override {
    quit = want_quit;
    if (b != held) seen.push_back(b);
    held = b;
    for (int y = 0; y < 200; ++y)
      for (int x = 0; x < 320; ++x) px[size_t(y) * size_t(stride) + size_t(x)] = 0x123456;
    return true;
  }
  void close_screen() override {
    held = 0;
    open = false;
    ++closed;
  }
};

struct ScreenPlatform : twill::NullPlatform {
  struct Host : twill::PluginHost {
    ScreenPlugin* last = nullptr;
    std::vector<twill::PluginInfo> list() override { return {}; }
    std::unique_ptr<twill::PluginInstance> load(const std::string&, const std::string&, int, std::string&) override {
      auto p = std::make_unique<ScreenPlugin>();
      last = p.get();
      return p;
    }
  } host;
  twill::PluginHost* plugins() override { return &host; }
};

// The plugin's screen covers the display with the buttons its: one held when it opened only once
// let go of, and never Menu, which closes it (its buttons let go of first) without opening a panel.
// It closes when the plugin asks, too.
void test_ui_plugin_screen() {
  ScreenPlatform platform;
  twill::App app{platform};
  twill::Canvas canvas;
  canvas.resize(1024, 768);
  platform.write_file(twill::App::kAutosaveName, twill::save_project(plugin_project()));
  app.start();
  auto step = [&](uint32_t held) {
    platform.set_held(held);
    platform.advance_ms(16);
    twill::InputState in;
    platform.poll_input(in);
    app.frame(in, canvas);
    canvas.take_dirty();
  };
  step(0);
  ScreenPlugin* fake = platform.host.last;
  CHECK(fake != nullptr);
  if (!fake) return app.stop();
  step(twill::kA);
  CHECK(app.open_plugin_screen(0));
  CHECK(app.plugin_screen_open() && fake->open);
  step(twill::kA);  // still held from opening it: not the plugin's
  CHECK(fake->held == 0);
  step(0);
  step(twill::kB);
  CHECK(fake->held == twill::kB);
  // Its frame, centred on black.
  CHECK((canvas.pixels()[size_t(384) * 1024 + 512] & 0xffffff) == 0x123456);
  CHECK((canvas.pixels()[size_t(10) * 1024 + 10] & 0xffffff) == 0);
  step(twill::kB | twill::kMenu);
  CHECK(!app.plugin_screen_open() && !fake->open && fake->closed == 1 && fake->held == 0);
  for (uint32_t b : fake->seen) CHECK(!(b & twill::kMenu));
  step(twill::kB);
  step(0);
  CHECK(!app.inspector_open());  // the Menu let go of after closing it opened nothing
  CHECK(app.open_plugin_screen(0));
  step(0);
  fake->want_quit = true;
  step(0);
  CHECK(!app.plugin_screen_open() && fake->closed == 2);
  fake->want_quit = false;
  // Where Menu is for quitting, it opens the quit menu over the plugin's screen, Back to Twill first;
  // the plugin's buttons are let go of while it shows.
  platform.menu_is_for_quitting = true;
  CHECK(app.open_plugin_screen(0));
  step(0);
  step(twill::kB);
  CHECK(fake->held == twill::kB);
  step(twill::kB | twill::kMenu);
  CHECK(app.quit_menu_open() && app.plugin_screen_open() && fake->held == 0);
  CHECK((app.quit_menu_items() == std::vector<std::string>{"Back to Twill", "Sleep", "Quit Twill"}));
  step(0);
  step(twill::kB);  // closed: back on the plugin's screen
  step(0);
  CHECK(!app.quit_menu_open() && app.plugin_screen_open() && fake->held == 0);
  step(twill::kMenu);
  step(0);
  step(twill::kA);  // Back to Twill
  step(0);
  CHECK(!app.quit_menu_open() && !app.plugin_screen_open() && fake->closed == 3);
  CHECK(!app.inspector_open());
  app.stop();
}
#endif

struct TestCase {
  const char* name;
  void (*fn)();
};

}  // namespace

int main(int argc, char** argv) {
  const char* filter = nullptr;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--update-golden") == 0) g_update_golden = true;
    else if (std::strcmp(argv[i], "--golden-dir") == 0 && i + 1 < argc) g_golden_dir = argv[++i];
    else filter = argv[i];
  }
  const TestCase tests[] = {
      {"timing_at_120", test_timing_at_120},
      {"reused_pluck_starts_silent", test_reused_pluck_starts_silent},
      {"chiptune_arpeggio", test_chiptune_arpeggio},
      {"performance_benchmark", test_performance_benchmark},
      {"benchmark_calibration", test_benchmark_calibration},
      {"benchmark_stall", test_benchmark_stall},
      {"benchmark_controls", test_benchmark_controls},
      {"benchmark_forgets_a_finger_lifted_meanwhile", test_benchmark_forgets_a_finger_lifted_meanwhile},
      {"ui_touch_bar_ends_its_undo_step_behind_the_browser", test_ui_touch_bar_ends_its_undo_step_behind_the_browser},
      {"benchmark_remote_stop", test_benchmark_remote_stop},
      {"benchmark_start_stop", test_benchmark_start_stop},
#ifndef __EMSCRIPTEN__
      {"benchmark_both", test_benchmark_both},
#endif
      {"ui_settings_order", test_ui_settings_order},
      {"ui_arrange_stretch_extends", test_ui_arrange_stretch_extends},
      {"ui_arrange_repeat_preview", test_ui_arrange_repeat_preview},
      {"ui_arrange_edge_follows", test_ui_arrange_edge_follows},
      {"ui_arrange_no_repeat", test_ui_arrange_no_repeat},
      {"ui_output_boost", test_ui_output_boost},
      {"power_supply", test_power_supply},
      {"battery_hook", test_battery_hook},
      {"battery_label", test_battery_label},
      {"ui_battery", test_ui_battery},
      {"top_bar_stability", test_top_bar_stability},
      {"playback_top_bar_redraws", test_playback_top_bar_redraws},
      {"playback_top_bar_is_current", test_playback_top_bar_is_current},
      {"playback_voices_full_shown", test_playback_voices_full_shown},
      {"top_bar_load_held", test_top_bar_load_held},
      {"playback_draw_rate", test_playback_draw_rate},
      {"benchmark_live_drawing", test_benchmark_live_drawing},
      {"fit_text", test_fit_text},
      {"ui_pick_multisample", test_ui_pick_multisample},
      {"sfz_reader", test_sfz_reader},
      {"ui_browser_jumps", test_ui_browser_jumps},
      {"sfz_playing", test_sfz_playing},
      {"sfz_unreadable_tuning_stays_in_the_sample", test_sfz_unreadable_tuning_stays_in_the_sample},
      {"app_multisample", test_app_multisample},
      {"dspreset_reader", test_dspreset_reader},
      {"multisample_playing", test_multisample_playing},
      {"multisample_loop", test_multisample_loop},
      {"multisample_loop_crossfade", test_multisample_loop_crossfade},
      {"ui_browser_bundles", test_ui_browser_bundles},
      {"stepped_param_names", test_stepped_param_names},
      {"ui_undo_delete_select_first", test_ui_undo_delete_select_first},
      {"ui_arrangement_steps_over_clips", test_ui_arrangement_steps_over_clips},
      {"ui_chiptune_preview_ends", test_ui_chiptune_preview_ends},
      {"timing_at_odd_tempo", test_timing_at_odd_tempo},
      {"loop_region", test_loop_region},
      {"track_timing", test_track_timing},
      {"track_timing_in_loop", test_track_timing_in_loop},
      {"swing", test_swing},
      {"swing_ticks", test_swing_ticks},
      {"time_signature", test_time_signature},
      {"swing_odd_bars", test_swing_odd_bars},
      {"swing_in_loop", test_swing_in_loop},
      {"placement_loops_its_clip", test_placement_loops_its_clip},
      {"placement_offset", test_placement_offset},
      {"probability", test_probability},
      {"parameter_locks", test_parameter_locks},
      {"mute_and_solo", test_mute_and_solo},
      {"track_limit", test_track_limit},
      {"sound_is_produced", test_sound_is_produced},
      {"wave_harmonics", test_wave_harmonics},
      {"wave_aliasing", test_wave_aliasing},
      {"wave_legato", test_wave_legato},
      {"wave_is_saved", test_wave_is_saved},
      {"ui_simple_wave", test_ui_simple_wave},
      {"drum_sends_stay_with_the_drum", test_drum_sends_stay_with_the_drum},
      {"file_round_trip", test_file_round_trip},
      {"low_high_pass_filter", test_low_high_pass_filter},
      {"filter_coefficients_apply", test_filter_coefficients_apply},
      {"cut_notes_fade", test_cut_notes_fade},
      {"sound_preset_file", test_sound_preset_file},
      {"ui_sound_presets", test_ui_sound_presets},
      {"file_skips_unknown_data", test_file_skips_unknown_data},
      {"file_rejects_damage", test_file_rejects_damage},
      {"undo_redo", test_undo_redo},
      {"snapshot_handoff_under_load", test_snapshot_handoff_under_load},
      {"same_output_at_any_block_size", test_same_output_at_any_block_size},
      {"touching_notes_retrigger_unless_legato", test_touching_notes_retrigger_unless_legato},
      {"voices_stolen_counted", test_voices_stolen_counted},
      {"multisample_layers_count_once", test_multisample_layers_count_once},
      {"fast_tanh", test_fast_tanh},
      {"dry_span_wake", test_dry_span_wake},
      {"effects_sleep_and_wake", test_effects_sleep_and_wake},
      {"decayed_voice_stops_rendering", test_decayed_voice_stops_rendering},
      {"quiet_voices_come_back", test_quiet_voices_come_back},
      {"batches_wake_sleeping_voices", test_batches_wake_sleeping_voices},
      {"boosted_tails_fade_out", test_boosted_tails_fade_out},
      {"long_notes_keep_their_tails", test_long_notes_keep_their_tails},
      {"loud_tones_fade_out", test_loud_tones_fade_out},
      {"slow_releases_fade_out", test_slow_releases_fade_out},
      {"resonant_releases_fade_out", test_resonant_releases_fade_out},
      {"moving_tones_fade_out", test_moving_tones_fade_out},
      {"boosted_ringing_fades_out", test_boosted_ringing_fades_out},
      {"synth_after_a_drum_keeps_its_level", test_synth_after_a_drum_keeps_its_level},
      {"drum_decay_keeps_its_slope", test_drum_decay_keeps_its_slope},
      {"sleeping_voice_wakes_on_the_grid", test_sleeping_voice_wakes_on_the_grid},
      {"live_notes_start_on_the_grid", test_live_notes_start_on_the_grid},
      {"boosted_leftovers_free_their_voices", test_boosted_leftovers_free_their_voices},
      {"boosted_quiet_tail_keeps_playing", test_boosted_quiet_tail_keeps_playing},
      {"reused_voice_starts_its_envelope_at_once", test_reused_voice_starts_its_envelope_at_once},
      {"delay_sleep_matches_awake", test_delay_sleep_matches_awake},
      {"master_compressor", test_master_compressor},
      {"master_compressor", test_master_compressor_follows_settings},
      {"master_limiter", test_master_limiter},
      {"golden_render", test_golden_render},
      {"sample_decode_and_resample", test_sample_decode_and_resample},
      {"sampler_pitch_follows_note", test_sampler_pitch_follows_note},
      {"sampler_slices_and_kit", test_sampler_slices_and_kit},
      {"sampler_loop_sustains", test_sampler_loop_sustains},
      {"kit_voices_per_drum", test_kit_voices_per_drum},
      {"kit_one_shot", test_kit_one_shot},
      {"sampler_transient_slices", test_sampler_transient_slices},
      {"filter_darkens", test_filter_darkens},
      {"modulators", test_modulators},
      {"legato_keeps_modulators", test_legato_keeps_modulators},
      {"lfo_phase_modes", test_lfo_phase_modes},
      {"automation_lane", test_automation_lane},
      {"send_effects", test_send_effects},
      {"kit_slot_sends", test_kit_slot_sends},
      {"reverb_types", test_reverb_types},
      {"delay_width", test_delay_width},
      {"batch_note_boundaries", test_batch_note_boundaries},
      {"worker_threads_same_output", test_worker_threads_same_output},
      {"worker_cpu_cap", test_worker_cpu_cap},
      {"subdivision_dispatch", test_subdivision_dispatch},
      {"subdivision_worker_plan", test_subdivision_worker_plan},
      {"ui_stall_guard", test_ui_stall_guard},
      {"ui_blocked_audio_yields", test_ui_blocked_audio_yields},
      {"safe_slot_queue", test_safe_slot_queue},
      {"worker_wake_after_idle", test_worker_wake_after_idle},
      {"delay_divisions", test_delay_divisions},
      {"effect_automation", test_effect_automation},
      {"midi_parser", test_midi_parser},
      {"midi_out_track", test_midi_out_track},
      {"midi_clock_out", test_midi_clock_out},
      {"midi_out_cc", test_midi_out_cc},
      {"clock_follower", test_clock_follower},
      {"midi_sender_timing", test_midi_sender_timing},
      {"midi_sender_thread", test_midi_sender_thread},
      {"live_notes", test_live_notes},
      {"audio_load", test_audio_load},
      {"load_label", test_load_label},
      {"render_trace_summary", test_render_trace_summary},
      {"keep_awake", test_keep_awake},
      {"audio_buffer_setting", test_audio_buffer_setting},
      {"wavetable_batch_edits", test_wavetable_batch_edits},
      {"factory_wave_coefficients", test_factory_wave_coefficients},
      {"wavetable_storage", test_wavetable_storage},
      {"pad_register_changes", test_pad_register_changes},
      {"main_output_continuity", test_main_output_continuity},
      {"pluck_batch_releases", test_pluck_batch_releases},
      {"automated_batches", test_automated_batches},
      {"batched_modulation_sounds_exact", test_batched_modulation_sounds_exact},
      {"batched_automation_settles", test_batched_automation_settles},
      {"pluck_string_continuity", test_pluck_string_continuity},
      {"adsr_drives_modulation_amounts", test_adsr_drives_modulation_amounts},
      {"ui_roll_add_move_resize_delete_undo", test_ui_roll_add_move_resize_delete_undo},
      {"ui_roll_fine_nudge", test_ui_roll_fine_nudge},
      {"ui_copy_paste", test_ui_copy_paste},
      {"ui_undo_paste_alone", test_ui_undo_paste_alone},
      {"ui_note_panel_start_length_snap", test_ui_note_panel_start_length_snap},
      {"ui_rectangle_select_and_delete", test_ui_rectangle_select_and_delete},
      {"ui_arrangement_new_clip_and_undo", test_ui_arrangement_new_clip_and_undo},
      {"ui_time_signature", test_ui_time_signature},
      {"ui_sound_view_kit", test_ui_sound_view_kit},
      {"ui_unused_samples_freed", test_ui_unused_samples_freed},
      {"ui_browser_up_a_folder", test_ui_browser_up_a_folder},
      {"ui_track_settings_engine_to_sampler", test_ui_track_settings_engine_to_sampler},
      {"ui_lane_velocity_and_automation", test_ui_lane_velocity_and_automation},
      {"ui_project_tempo", test_ui_project_tempo},
      {"ui_shoulder_buttons", test_ui_shoulder_buttons},
      {"ui_play_from_cursor", test_ui_play_from_cursor},
      {"ui_playhead_redraws_cleanly", test_ui_playhead_redraws_cleanly},
      {"ui_x_and_y_in_sound_and_mixer", test_ui_x_and_y_in_sound_and_mixer},
      {"ui_select_all", test_ui_select_all},
      {"ui_song_names", test_ui_song_names},
      {"ui_menu_opens_project", test_ui_menu_opens_project},
      {"ui_dark_mode_setting", test_ui_dark_mode_setting},
      {"ui_move_and_clear_track", test_ui_move_and_clear_track},
      {"ui_track_names", test_ui_track_names},
      {"ui_add_note_on_midi_out_track", test_ui_add_note_on_midi_out_track},
      {"ui_keyboard_into_midi_out_track", test_ui_keyboard_into_midi_out_track},
      {"ui_inspector_scrolls", test_ui_inspector_scrolls},
      {"ui_mixer", test_ui_mixer},
      {"pointer_gestures", test_pointer_gestures},
      {"ui_pointer_panels", test_ui_pointer_panels},
      {"ui_pointer_double_click_opens_once", test_ui_pointer_double_click_opens_once},
      {"ui_pointer_roll", test_ui_pointer_roll},
      {"ui_touch_roll", test_ui_touch_roll},
      {"ui_two_fingers_pan_and_pinch", test_ui_two_fingers_pan_and_pinch},
      {"ui_touch_held_press_is_let_go", test_ui_touch_held_press_is_let_go},
      {"ui_touch_new_press_survives_the_old_one_ending", test_ui_touch_new_press_survives_the_old_one_ending},
      {"ui_touch_key_is_let_go_behind_whatever_opened", test_ui_touch_key_is_let_go_behind_whatever_opened},
      {"ui_touch_tap_needs_its_own_press", test_ui_touch_tap_needs_its_own_press},
      {"ui_touch_edits_stay_separate_undo_steps", test_ui_touch_edits_stay_separate_undo_steps},
      {"ui_pointer_arrangement", test_ui_pointer_arrangement},
      {"ui_touch_arrangement", test_ui_touch_arrangement},
      {"ui_pointer_mixer", test_ui_pointer_mixer},
      {"ui_pointer_sound", test_ui_pointer_sound},
      {"recorder", test_recorder},
      {"sample_decode_limits", test_sample_decode_limits},
#ifndef __EMSCRIPTEN__
      {"bounded_sample_loads", test_bounded_sample_loads},
      {"sample_budget_project_switch", test_sample_budget_project_switch},
#endif
      {"resampler", test_resampler},
      {"output_at_44k", test_output_at_44k},
      {"resampler_up", test_resampler_up},
      {"engine_rates_timing", test_engine_rates_timing},
      {"engine_rates_synth_pitch", test_engine_rates_synth_pitch},
      {"voice_ignores_used_memory", test_voice_ignores_used_memory},
      {"engine_rates_all_engines", test_engine_rates_all_engines},
      {"engine_rates_high_notes", test_engine_rates_high_notes},
      {"engine_rates_sampler", test_engine_rates_sampler},
      {"engine_rates_envelope", test_engine_rates_envelope},
      {"engine_rates_lfo", test_engine_rates_lfo},
      {"engine_rates_effects", test_engine_rates_effects},
      {"engine_rates_preview", test_engine_rates_preview},
      {"engine_rates_load", test_engine_rates_load},
      {"engine_rate_setting", test_engine_rate_setting},
      {"engine_rate_waits_for_stop", test_engine_rate_waits_for_stop},
      {"engine_rate_change_fails", test_engine_rate_change_fails},
      {"engine_rate_at_the_device", test_engine_rate_at_the_device},
      {"engine_rate_leaves_renders", test_engine_rate_leaves_renders},
      {"voice_limit_is_the_most_that_sound", test_voice_limit_is_the_most_that_sound},
      {"voice_limit_setting", test_voice_limit_setting},
      {"voice_limit_untouched_follows_the_device", test_voice_limit_untouched_follows_the_device},
      {"voice_limit_bad_settings", test_voice_limit_bad_settings},
      {"voice_limit_waits_for_stop", test_voice_limit_waits_for_stop},
      {"voice_limit_change_fails", test_voice_limit_change_fails},
      {"voice_limit_lifts_the_synth_cap", test_voice_limit_lifts_the_synth_cap},
      {"voice_limit_in_exports", test_voice_limit_in_exports},
      {"voice_limit_ends_midi_notes", test_voice_limit_ends_midi_notes},
      {"voices_full_follows_the_limit", test_voices_full_follows_the_limit},
      {"benchmark_engine_rate", test_benchmark_engine_rate},
      {"recorder_stereo", test_recorder_stereo},
      {"alsa_formats", test_alsa_formats},
      {"ui_recorder", test_ui_recorder},
      {"ui_no_sound_said", test_ui_no_sound_said},
      {"ui_recorder_pointer", test_ui_recorder_pointer},
      {"ui_recorder_bad_input", test_ui_recorder_bad_input},
      {"ui_recorder_default_only", test_ui_recorder_default_only},
      {"ui_recorder_default_fails", test_ui_recorder_default_fails},
      {"ui_recorder_midi_hushed", test_ui_recorder_midi_hushed},
      {"ui_recorder_speakers", test_ui_recorder_speakers},
      {"ui_project_files", test_ui_project_files},
      {"ui_render_dialogs", test_ui_render_dialogs},
      {"ui_midi_record_and_clock", test_ui_midi_record_and_clock},
      {"ui_follow_midi_clock", test_ui_follow_midi_clock},
      {"ui_autosave_and_reload", test_ui_autosave_and_reload},
      {"ui_autosave_waits_for_stop", test_ui_autosave_waits_for_stop},
      {"ui_arrangement_selection", test_ui_arrangement_selection},
      {"ui_arrangement_y_on_release", test_ui_arrangement_y_on_release},
      {"ui_arrangement_y_hold_selects", test_ui_arrangement_y_hold_selects},
      {"ui_screenshot_on_request", test_ui_screenshot_on_request},
      {"ui_quit_menu", test_ui_quit_menu},
      {"ui_quitting", test_ui_quitting},
#if TWILL_PLUGINS
      {"plugin_track_plays", test_plugin_track_plays},
      {"plugin_on_a_helper", test_plugin_on_a_helper},
      {"plugin_live_and_stop", test_plugin_live_and_stop},
      {"plugin_file_round_trip", test_plugin_file_round_trip},
      {"plugin_moves_with_its_track", test_plugin_moves_with_its_track},
      {"ui_plugin_screen", test_ui_plugin_screen},
#endif
  };
  int run = 0;
  for (const TestCase& t : tests) {
    if (filter && !std::strstr(t.name, filter)) continue;
    int before = g_failures;
    t.fn();
    std::printf("%s %s\n", g_failures == before ? "ok  " : "FAIL", t.name);
    ++run;
  }
  std::printf("%d tests, %d failed checks\n", run, g_failures);
  return g_failures ? 1 : 0;
}
