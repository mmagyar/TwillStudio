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
#include <ctime>
#include <thread>
#include <vector>

#include "app/App.h"
#include "app/ArrangementView.h"
#include "engine/Effects.h"
#include "engine/Engine.h"
#include "gfx/Canvas.h"
#include "engine/PlaitsVoice.h"
#include "model/ProjectFile.h"
#include "platform/null/NullPlatform.h"

namespace {

using Clock = std::chrono::steady_clock;

double thread_cpu_us() {
  timespec ts{};
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
  return double(ts.tv_sec) * 1e6 + double(ts.tv_nsec) / 1e3;
}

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

// Moving a small selection on a long track: the track has almost all the placements and the other
// two one each, so the selection is always three clips.
void arrangement_moves() {
  constexpr twill::Tick bar = 4 * twill::kTicksPerQuarter;
  for (int placements : {16, 100, 1000}) {
    twill::NullPlatform platform(1024, 768, 2.0f);
    twill::Project project;
    for (int t = 0; t < 3; ++t) {
      project.tracks.emplace_back();
      twill::Clip& clip = project.add_clip(t, bar);
      const int count = t == 0 ? placements - 2 : 1;
      for (int i = 0; i < count; ++i)
        project.tracks[t].arrangement.push_back(twill::Placement{twill::Tick(i) * 2 * bar, clip.id, 0, bar});
    }
    platform.write_file(twill::App::kAutosaveName, twill::save_project(project));
    twill::App app(platform);
    app.start();
    const bool loaded = app.project().tracks.size() >= 3 &&
                        app.project().tracks[0].arrangement.size() == size_t(placements - 2) &&
                        app.project().tracks[1].arrangement.size() == 1 &&
                        app.project().tracks[2].arrangement.size() == 1;
    if (!loaded) {
      std::printf("arrangement move, %d placements: fixture failed to load\n", placements);
      app.stop();
      continue;
    }
    twill::Canvas canvas;
    canvas.resize(1024, 768);
    twill::InputState in;
    auto frame = [&](uint32_t held) {
      platform.set_held(held);
      platform.advance_ms(16);
      platform.poll_input(in);
      app.frame(in, canvas);
      canvas.take_dirty();
    };
    frame(0);
    frame(twill::kY);
    frame(twill::kY | twill::kDown);
    frame(twill::kY);
    frame(twill::kY | twill::kDown);
    frame(0);
    twill::ArrangementView& view = app.arrangement();
    for (int warmup = 0; warmup < 3; ++warmup) {
      view.move_selection(1);
      view.move_selection(-1);
    }
    std::vector<double> times;
    bool valid = view.selected_count() == 3;
    for (int i = 0; i < 60; ++i) {
      uint64_t revision = app.history().revision();
      const double right_start = thread_cpu_us();
      const bool moved_right = view.move_selection(1);
      times.push_back(thread_cpu_us() - right_start);
      valid = valid && moved_right && app.history().revision() > revision &&
              app.project().tracks[0].arrangement.front().start == bar &&
              app.project().tracks[1].arrangement.front().start == bar &&
              app.project().tracks[2].arrangement.front().start == bar;
      revision = app.history().revision();
      const double left_start = thread_cpu_us();
      const bool moved_left = view.move_selection(-1);
      times.push_back(thread_cpu_us() - left_start);
      valid = valid && moved_left && app.history().revision() > revision &&
              app.project().tracks[0].arrangement.front().start == 0 &&
              app.project().tracks[1].arrangement.front().start == 0 &&
              app.project().tracks[2].arrangement.front().start == 0;
    }
    std::sort(times.begin(), times.end());
    std::printf("arrangement move, %d placements, 3 selected: median %.1f us CPU, %.1f-%.1f us (%zu moves)%s\n",
                placements, times[times.size() / 2], times.front(), times.back(), times.size(),
                valid ? "" : ", move failed");
    app.stop();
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

  arrangement_moves();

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
  return 0;
}
