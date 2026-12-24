#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cinttypes>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <semaphore.h>
#include <spawn.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "AudioEquivTape.h"
#include "HelperLanesTape.h"
#include "PluckTape.h"

#include "app/App.h"
#include "app/DemoSong.h"
#include "audio/SafeSlotQueue.h"
#include "engine/Dispatch.h"
#include "engine/Engine.h"
#include "engine/PluckBatch.h"
#include "engine/SamplerRun.h"
#include "engine/Sample.h"
#include "engine/Snapshot.h"
#include "gfx/Canvas.h"
#include "model/ProjectFile.h"
#include "perf/Counters.h"
#include "perf/DispatchCapture.h"
#include "perf/RealtimeAudit.h"
#include "perf/RenderTrace.h"
#include "platform/null/NullPlatform.h"

#include "Measurement.h"

extern char** environ;

namespace {

using twill::perf_case::kAudioChannels;
using twill::perf_case::kAudioFrames;
using twill::perf_case::kAudioInc;
using twill::perf_case::kAudioPos;
using twill::perf_case::kQueueBlock;

uint64_t counter(twill::perf::Counter which) { return twill::perf::read(which); }

struct EditorUi {
  twill::NullPlatform platform{1024, 768, 1.0f};
  twill::App app{platform};
  twill::Canvas canvas;

  EditorUi() {
    canvas.resize(1024, 768);
    if (!app.start()) fail("editor: the app did not start");
    step(0);
  }
  ~EditorUi() { app.stop(); }

  void step(uint32_t held) {
    platform.set_held(held);
    platform.advance_ms(16);
    twill::InputState in;
    platform.poll_input(in);
    app.frame(in, canvas);
    canvas.take_dirty();
  }
  void tap(uint32_t buttons, uint32_t hold = 0) {
    step(hold);
    step(hold | buttons);
    step(hold);
  }
  const twill::Clip& clip() { return *app.open_clip(); }
};

void run_editor(const std::string& output_path, const std::string& inject) {
  EditorUi ui;
  const twill::Project initial = ui.app.project();
  const std::vector<uint8_t> initial_bytes = twill::save_project(initial);
  const std::vector<twill::Note> initial_notes = ui.clip().notes;
  const size_t notes_before = initial_notes.size();

  twill::perf::reset();
  ui.tap(twill::kRight, twill::kSelect);
  if (ui.app.view() != twill::App::View::PianoRoll) fail("editor: the piano roll did not open");

  for (int i = 0; i < 6; ++i) ui.tap(i % 2 ? twill::kDown : twill::kRight);
  ui.tap(twill::kRight);
  ui.tap(twill::kA);
  if (ui.clip().notes.size() != notes_before + 1) fail("editor: the note was not added");

  ui.step(twill::kA);
  ui.step(twill::kA | twill::kRight);
  ui.step(twill::kA);
  ui.step(0);

  ui.step(twill::kB);
  ui.step(twill::kB | twill::kRight);
  ui.step(twill::kB);
  ui.step(twill::kB | twill::kRight);
  ui.step(twill::kB);
  ui.step(0);

  ui.tap(twill::kB);
  if (ui.clip().notes.size() != notes_before) fail("editor: the note was not deleted");
  for (int i = 0; i < 4; ++i) ui.tap(twill::kB, twill::kSelect);
  if (ui.clip().notes != initial_notes) fail("editor: undo did not restore the clip");
  if (inject == "excess-op") {
    ui.canvas.reset_clip();
    ui.canvas.fill(twill::Rect{0, 0, 1, 1}, twill::Color::rgb(0xFFFFFF));
  }

  const twill::Project final = ui.app.project();
  const std::vector<uint8_t> final_bytes = twill::save_project(final);

  Output output(output_path);
  output.text("twill-perf/editor/1\n");
  output.write(ui.canvas.pixels(), size_t(ui.canvas.width()) * size_t(ui.canvas.height()) * sizeof(uint32_t));
  output.u32(uint32_t(final_bytes.size()));
  output.write(final_bytes.data(), final_bytes.size());
  output.close();

  std::vector<Count> counts = {
      {"editor_frames", counter(twill::perf::kEditorFrames)},
      {"roll_row_builds", counter(twill::perf::kRollRowBuilds)},
      {"roll_row_comparisons", counter(twill::perf::kRollRowComparisons)},
      {"roll_notes_scanned", counter(twill::perf::kRollNotesScanned)},
      {"roll_notes_drawn", counter(twill::perf::kRollNotesDrawn)},
      {"canvas_fills", counter(twill::perf::kCanvasFills)},
      {"canvas_pixels", counter(twill::perf::kCanvasPixels)},
  };
  const std::vector<Unit> units = {
      {"editor_frames", "frame"},
      {"roll_row_builds", "row_rebuild"},
      {"roll_row_comparisons", "row_comparison"},
      {"roll_notes_scanned", "note"},
      {"roll_notes_drawn", "note_fill"},
      {"canvas_fills", "fill_call"},
      {"canvas_pixels", "pixel"},
  };
  const std::vector<Input> inputs = {{"project", hex_digest(initial_bytes.data(), initial_bytes.size())}};
  print_measurement("editor", units, counts, inputs, output.bytes);
}

struct QueueEvent {
  int block = 0;
  std::string action;
  long long value = 0;
};

std::vector<std::string> split_lines(const std::string& text) {
  std::vector<std::string> lines;
  size_t start = 0;
  while (start < text.size()) {
    size_t end = text.find('\n', start);
    if (end == std::string::npos) end = text.size();
    std::string line = text.substr(start, end - start);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (!line.empty()) lines.push_back(line);
    start = end + 1;
  }
  return lines;
}

std::vector<std::string> words(const std::string& line) {
  std::vector<std::string> out;
  size_t i = 0;
  while (i < line.size()) {
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    const size_t start = i;
    while (i < line.size() && line[i] != ' ' && line[i] != '\t') ++i;
    if (i > start) out.push_back(line.substr(start, i - start));
  }
  return out;
}

std::vector<QueueEvent> read_tape(const std::string& path) {
  std::vector<uint8_t> bytes;
  if (!read_file(path, bytes)) fail("queue: the tape %s is missing or unreadable", path.c_str());
  std::vector<QueueEvent> events;
  for (const std::string& line : split_lines(std::string(bytes.begin(), bytes.end()))) {
    if (line[0] == '#') continue;
    const std::vector<std::string> parts = words(line);
    if (parts.size() < 2) fail("queue: bad tape line: %s", line.c_str());
    QueueEvent event;
    event.block = std::atoi(parts[0].c_str());
    event.action = parts[1];
    event.value = parts.size() > 2 ? std::atoll(parts[2].c_str()) : 0;
    events.push_back(event);
  }
  if (events.empty()) fail("queue: the tape %s has no events", path.c_str());
  return events;
}

twill::Project read_project(const std::string& path) {
  std::vector<uint8_t> bytes;
  if (!read_file(path, bytes)) fail("queue: the project %s is missing or unreadable", path.c_str());
  twill::Project project;
  std::vector<std::pair<int, uint32_t>> clip_ids;
  bool tempo_set = false;
  for (const std::string& line : split_lines(std::string(bytes.begin(), bytes.end()))) {
    if (line[0] == '#') continue;
    const std::vector<std::string> parts = words(line);
    if (parts.empty()) continue;
    if (parts[0] == "tempo" && parts.size() == 2) {
      project.tempo = float(std::atof(parts[1].c_str()));
      tempo_set = true;
    } else if (parts[0] == "loop" && parts.size() == 3) {
      project.loop = true;
      project.loop_start = twill::Tick(std::atoll(parts[1].c_str()));
      project.loop_end = twill::Tick(std::atoll(parts[2].c_str()));
    } else if (parts[0] == "track" && parts.size() == 3) {
      twill::Track track;
      track.name = parts[1];
      track.voices = std::atoi(parts[2].c_str());
      track.colour = uint32_t(project.tracks.size());
      project.tracks.push_back(track);
    } else if (parts[0] == "note" && parts.size() == 5) {
      const int track = std::atoi(parts[1].c_str());
      if (track < 0 || track >= int(project.tracks.size())) fail("queue: note on track %d", track);
      uint32_t clip_id = 0;
      for (const auto& entry : clip_ids)
        if (entry.first == track) clip_id = entry.second;
      if (!clip_id) {
        const twill::Tick length = twill::Tick(4 * twill::kTicksPerQuarter);
        twill::Clip& clip = project.add_clip(track, length);
        project.tracks[size_t(track)].arrangement.push_back(twill::Placement{0, clip.id, 0, length});
        clip_id = clip.id;
        clip_ids.push_back({track, clip_id});
      }
      twill::Clip* clip = project.find_clip(clip_id);
      if (!clip) fail("queue: clip %u vanished", clip_id);
      twill::Note note;
      note.id = clip->next_note_id++;
      note.start = twill::Tick(std::atoll(parts[2].c_str()));
      note.pitch = uint8_t(std::atoi(parts[3].c_str()));
      note.length = twill::Tick(std::atoll(parts[4].c_str()));
      clip->notes.push_back(note);
    } else {
      fail("queue: bad project line: %s", line.c_str());
    }
  }
  if (!tempo_set || project.tracks.empty()) fail("queue: the project %s is incomplete", path.c_str());
  for (const auto& entry : clip_ids) {
    twill::Clip* clip = project.find_clip(entry.second);
    if (clip) clip->sort();
  }
  return project;
}

struct QueueObserver : twill::Engine::Observer {
  struct On {
    uint64_t sample;
    int track;
    uint8_t pitch;
  };
  std::vector<On> ons;

  void note_on(int track, uint8_t pitch, uint64_t sample, const twill::MacroParams&) override {
    ons.push_back(On{sample, track, pitch});
  }
};

void run_queue(const std::string& output_path, const std::string& tape_path, const std::string& project_path,
               const std::string& inject) {
  std::vector<QueueEvent> events = read_tape(tape_path);
  const twill::Project project = read_project(project_path);
  if (inject == "lost-queue-event") {
    for (size_t i = 0; i < events.size(); ++i)
      if (events[i].action != "submit" && events[i].action != "play") {
        events.erase(events.begin() + long(i));
        break;
      }
  }

  const std::vector<uint8_t> project_bytes = twill::save_project(project);
  int last_block = 0;
  for (const QueueEvent& event : events) last_block = std::max(last_block, event.block);
  const int blocks = last_block + 3;

  twill::Engine engine(16);
  QueueObserver observer;
  engine.set_observer(&observer);
  std::vector<float> audio;
  audio.reserve(size_t(blocks) * size_t(kQueueBlock) * 2);
  std::vector<float> buffer(size_t(kQueueBlock) * 2);
  size_t applied = 0;
  bool submitted = false;

  twill::perf::reset();
  size_t next = 0;
  for (int block = 0; block < blocks; ++block) {
    for (; next < events.size() && events[next].block == block; ++next) {
      const QueueEvent& event = events[next];
      if (event.action == "submit") {
        engine.submit(twill::build_snapshot(project, 16, 1));
        submitted = true;
      } else if (event.action == "play") {
        engine.play();
      } else if (event.action == "locate") {
        engine.locate(twill::Tick(event.value));
      } else if (event.action == "tempo") {
        engine.set_tempo_override(double(event.value));
      } else if (event.action == "stop") {
        engine.stop();
      } else {
        fail("queue: unknown tape action %s", event.action.c_str());
      }
      ++applied;
    }
    if (!submitted) fail("queue: the tape never submits a snapshot");
    engine.render(buffer.data(), kQueueBlock);
    engine.collect_garbage();
    audio.insert(audio.end(), buffer.begin(), buffer.end());
  }
  if (applied != events.size()) fail("queue: %zu tape events were not applied", events.size() - applied);

  Output output(output_path);
  output.text("twill-perf/queue/1\n");
  output.text("blocks=" + std::to_string(blocks) + "\n");
  output.text("events=" + std::to_string(observer.ons.size()) + "\n");
  for (const QueueObserver::On& on : observer.ons)
    output.text("on " + std::to_string(on.sample) + " " + std::to_string(on.track) + " " + std::to_string(on.pitch) + "\n");
  output.u32(uint32_t(audio.size()));
  output.write(audio.data(), audio.size() * sizeof(float));
  output.close();

  const std::vector<Count> counts = {
      {"engine_blocks", counter(twill::perf::kEngineBlocks)},
      {"engine_notes_started", counter(twill::perf::kEngineNotesStarted)},
      {"engine_voice_requests", counter(twill::perf::kEngineVoiceRequests)},
      {"engine_callbacks", engine.callbacks()},
      {"engine_voices_stolen", engine.voices_stolen()},
      {"queue_events_applied", applied},
      {"note_events", observer.ons.size()},
      {"audio_frames", audio.size() / 2},
  };
  const std::vector<Unit> units = {
      {"engine_blocks", "audio_callback"},
      {"engine_notes_started", "note"},
      {"engine_voice_requests", "voice_request"},
      {"engine_callbacks", "audio_callback"},
      {"engine_voices_stolen", "voice"},
      {"queue_events_applied", "tape_event"},
      {"note_events", "note"},
      {"audio_frames", "frame"},
  };
  const std::vector<Input> inputs = {{"project", hex_digest(project_bytes.data(), project_bytes.size())}};
  print_measurement("queue", units, counts, inputs, output.bytes);
}

constexpr int kRenderTraceAudioBlock = 256;
constexpr int kRenderTraceAudioFrames = 4096;

twill::Project render_trace_project() {
  twill::Project project;
  project.name = "Render trace";
  project.tempo = 120;
  twill::Track track;
  track.name = "Trace";
  track.macro.engine = 8;
  track.voices = 3;
  project.tracks.push_back(track);
  twill::Clip& clip = project.add_clip(0, 4 * twill::kTicksPerQuarter);
  for (int i = 0; i < 4; ++i) {
    twill::Note note;
    note.id = clip.next_note_id++;
    note.start = twill::Tick(i) * twill::kTicksPerQuarter;
    note.length = twill::kTicksPerQuarter / 2;
    note.pitch = uint8_t(60 + i * 4);
    clip.notes.push_back(note);
  }
  clip.sort();
  project.tracks[0].arrangement.push_back({0, clip.id, 0, clip.length});
  return project;
}

std::vector<float> render_trace_audio(twill::perf::TraceRecorder* trace) {
  const twill::Project project = render_trace_project();
  twill::Engine engine(8);
  engine.set_trace(trace);
  engine.submit(twill::build_snapshot(project, 8, 1));
  engine.play();
  std::vector<float> audio(size_t(kRenderTraceAudioFrames) * 2);
  for (int pos = 0; pos < kRenderTraceAudioFrames; pos += kRenderTraceAudioBlock) {
    const int frames = std::min(kRenderTraceAudioBlock, kRenderTraceAudioFrames - pos);
    engine.render(&audio[size_t(pos) * 2], frames);
  }
  return audio;
}

void run_render_trace(const std::string& output_path, const std::string& tape_path,
                      const std::string& expected_path, const std::string& inject) {
  bool tape_ok = false;
  const std::string tape_text = read_text(tape_path, tape_ok);
  if (!tape_ok) fail("render-trace: the tape %s is missing or unreadable", tape_path.c_str());
  twill::perf::TraceTape tape;
  std::string error;
  if (!twill::perf::parse_trace_tape(tape_text, tape, error)) fail("render-trace: %s", error.c_str());
  if (inject == "lost-trace-event") {
    bool removed = false;
    for (twill::perf::TraceScenario& scenario : tape.scenarios) {
      for (size_t i = 0; i < scenario.events.size(); ++i) {
        if (scenario.events[i].kind != twill::perf::TraceKind::Stage) continue;
        scenario.events.erase(scenario.events.begin() + long(i));
        removed = true;
        break;
      }
      if (removed) break;
    }
    if (!removed) fail("render-trace: the tape has no stage event to remove");
  }

  twill::perf::TraceRecorder recorder(64);
  const std::vector<float> plain = render_trace_audio(nullptr);
  const std::vector<float> instrumented = render_trace_audio(&recorder);
  const bool identical = plain == instrumented;
  const bool audible = std::any_of(plain.begin(), plain.end(), [](float sample) { return std::abs(sample) > 0.001f; });
  if (!audible && inject.empty()) fail("render-trace: the audio render is silent");
  if (!identical && inject.empty()) fail("render-trace: the instrumented render changed the audio");
  if (inject.empty()) {
    const size_t expected_blocks = size_t(kRenderTraceAudioFrames / kRenderTraceAudioBlock);
    if (recorder.lost() != 0 || recorder.size() != expected_blocks)
      fail("render-trace: captured %zu of %zu block events with %llu lost", recorder.size(), expected_blocks,
           static_cast<unsigned long long>(recorder.lost()));
    for (size_t i = 0; i < recorder.size(); ++i) {
      const twill::perf::TraceEvent& event = recorder.data()[i];
      if (event.kind != twill::perf::TraceKind::Block || event.block != i ||
          event.begin != i * uint64_t(kRenderTraceAudioBlock) ||
          event.end != (i + 1) * uint64_t(kRenderTraceAudioBlock))
        fail("render-trace: recorded block event %zu has the wrong span or id", i);
    }
  }

  std::string trace_text = "twill-perf/render-trace/1\n" + twill::perf::format_trace(tape);
  trace_text += "audio frames=" + std::to_string(kRenderTraceAudioFrames) +
                " identical=" + std::to_string(identical ? 1 : 0) +
                " trace_events=" + std::to_string(recorder.size()) +
                " trace_lost=" + std::to_string(recorder.lost()) + "\n";
  if (inject == "lost-formatted-event") {
    const size_t at = trace_text.find("\nstage ");
    const size_t end = at == std::string::npos ? at : trace_text.find('\n', at + 1);
    if (at == std::string::npos || end == std::string::npos)
      fail("render-trace: the formatted trace has no stage line to remove");
    trace_text.erase(at, end - at);
  }
  if (inject.empty()) {
    bool expected_ok = false;
    const std::string expected = read_text(expected_path, expected_ok);
    if (!expected_ok) fail("render-trace: the expected trace %s is missing or unreadable", expected_path.c_str());
    if (trace_text != expected) fail("render-trace: the trace does not match the expected output");
  }

  Output output(output_path);
  output.text(trace_text);
  output.close();

  auto summary = [&](const char* name) {
    for (const twill::perf::TraceScenario& scenario : tape.scenarios)
      if (scenario.name == name) return twill::perf::summarize(scenario);
    fail("render-trace: the tape has no scenario %s", name);
    return twill::perf::ScenarioSummary{};
  };
  const twill::perf::ScenarioSummary serial = summary("deadline-serial");
  const twill::perf::ScenarioSummary three = summary("deadline-three-workers");
  const twill::perf::ScenarioSummary shifted = summary("deadline-shifted");
  const twill::perf::ScenarioSummary overlap = summary("overlap-two-workers");
  uint64_t events = 0;
  uint64_t stage_ticks[6] = {};
  for (const twill::perf::TraceScenario& scenario : tape.scenarios) {
    const twill::perf::ScenarioSummary current = twill::perf::summarize(scenario);
    events += current.events;
    for (int stage = 0; stage < 6; ++stage) stage_ticks[stage] += current.stage_ticks[stage];
  }
  uint64_t formatted_events = 0;
  for (size_t at = 0; at < trace_text.size();) {
    const size_t end = trace_text.find('\n', at);
    const std::string line = trace_text.substr(at, end == std::string::npos ? std::string::npos : end - at);
    if (line.rfind("block ", 0) == 0 || line.rfind("stage ", 0) == 0 || line.rfind("worker ", 0) == 0)
      ++formatted_events;
    if (end == std::string::npos) break;
    at = end + 1;
  }

  const std::vector<Count> counts = {
      {"deadline_misses", serial.misses},
      {"excess_ticks", serial.excess},
      {"block_median_ticks", serial.median},
      {"block_p95_ticks", serial.p95},
      {"block_p99_ticks", serial.p99},
      {"block_max_ticks", serial.max},
      {"worker_busy_ticks", overlap.busy},
      {"worker_idle_ticks", overlap.idle},
      {"elapsed_ticks", overlap.elapsed},
      {"three_worker_misses", three.misses},
      {"three_worker_excess_ticks", three.excess},
      {"shifted_deadline_misses", shifted.misses},
      {"shifted_excess_ticks", shifted.excess},
      {"trace_events", events},
      {"trace_events_lost", events > formatted_events ? events - formatted_events : 0},
      {"stage_setup_ticks", stage_ticks[int(twill::perf::TraceStage::Setup)]},
      {"stage_schedule_ticks", stage_ticks[int(twill::perf::TraceStage::Schedule)]},
      {"stage_dispatch_ticks", stage_ticks[int(twill::perf::TraceStage::Dispatch)]},
      {"stage_mix_ticks", stage_ticks[int(twill::perf::TraceStage::Mix)]},
      {"stage_effects_ticks", stage_ticks[int(twill::perf::TraceStage::Effects)]},
      {"stage_master_ticks", stage_ticks[int(twill::perf::TraceStage::Master)]},
      {"audio_identical", identical ? 1u : 0u},
      {"audio_frames", uint64_t(plain.size() / 2)},
      {"audio_trace_events", recorder.size()},
      {"audio_trace_lost", recorder.lost()},
  };
  const std::vector<Unit> units = {
      {"deadline_misses", "block"},
      {"excess_ticks", "tick"},
      {"block_median_ticks", "tick"},
      {"block_p95_ticks", "tick"},
      {"block_p99_ticks", "tick"},
      {"block_max_ticks", "tick"},
      {"worker_busy_ticks", "tick"},
      {"worker_idle_ticks", "tick"},
      {"elapsed_ticks", "tick"},
      {"three_worker_misses", "block"},
      {"three_worker_excess_ticks", "tick"},
      {"shifted_deadline_misses", "block"},
      {"shifted_excess_ticks", "tick"},
      {"trace_events", "event"},
      {"trace_events_lost", "event"},
      {"stage_setup_ticks", "tick"},
      {"stage_schedule_ticks", "tick"},
      {"stage_dispatch_ticks", "tick"},
      {"stage_mix_ticks", "tick"},
      {"stage_effects_ticks", "tick"},
      {"stage_master_ticks", "tick"},
      {"audio_identical", "boolean"},
      {"audio_frames", "frame"},
      {"audio_trace_events", "event"},
      {"audio_trace_lost", "event"},
  };
  print_measurement("render-trace", units, counts, {}, output.bytes);
}


constexpr int kDispatchDemoFrames = 460800;
constexpr int kDispatchBlock = 1024;

struct DispatchScenario {
  std::string name;
  int lanes = 0;
  std::vector<std::vector<int>> batches;
};

bool parse_int(const std::string& text, int& out) {
  if (text.empty()) return false;
  errno = 0;
  char* end = nullptr;
  const long value = std::strtol(text.c_str(), &end, 10);
  if (errno != 0 || end != text.c_str() + text.size() || value < INT32_MIN || value > INT32_MAX) return false;
  out = int(value);
  return true;
}

std::vector<DispatchScenario> read_dispatch_tape(const std::string& path, const char* case_name) {
  bool ok = false;
  const std::string text = read_text(path, ok);
  if (!ok) fail("%s: the tape %s is missing or unreadable", case_name, path.c_str());
  std::vector<DispatchScenario> out;
  DispatchScenario* current = nullptr;
  for (const std::string& line : split_lines(text)) {
    if (line[0] == '#') continue;
    const std::vector<std::string> parts = words(line);
    if (parts.empty()) continue;
    if (parts[0] == "scenario") {
      if (parts.size() != 4 || parts[2] != "lanes") fail("%s: bad scenario line: %s", case_name, line.c_str());
      DispatchScenario scenario;
      scenario.name = parts[1];
      if (!parse_int(parts[3], scenario.lanes) || scenario.lanes < 1 || scenario.lanes > 8)
        fail("%s: bad lane count: %s", case_name, line.c_str());
      for (const DispatchScenario& existing : out)
        if (existing.name == scenario.name) fail("%s: duplicate scenario %s", case_name, scenario.name.c_str());
      out.push_back(std::move(scenario));
      current = &out.back();
    } else if (parts[0] == "batch") {
      if (!current) fail("%s: batch before scenario: %s", case_name, line.c_str());
      if (parts.size() < 2) fail("%s: empty batch: %s", case_name, line.c_str());
      std::vector<int> costs;
      costs.reserve(parts.size() - 1);
      for (size_t i = 1; i < parts.size(); ++i) {
        int cost = 0;
        if (!parse_int(parts[i], cost) || cost <= 0) fail("%s: bad cost in: %s", case_name, line.c_str());
        costs.push_back(cost);
      }
      current->batches.push_back(std::move(costs));
    } else {
      fail("%s: bad tape line: %s", case_name, line.c_str());
    }
  }
  if (out.empty()) fail("%s: the tape %s has no scenarios", case_name, path.c_str());
  for (const DispatchScenario& scenario : out)
    if (scenario.batches.empty()) fail("%s: scenario %s has no batches", case_name, scenario.name.c_str());
  return out;
}

struct DispatchEntry {
  int job = 0;
  int lane = 0;
  int64_t start = 0;
  int64_t end = 0;
};

struct DispatchBatchResult {
  int64_t ticks = 0;
  uint64_t claims = 0;
  std::vector<DispatchEntry> entries;
};

struct DispatchScenarioResult {
  int64_t ticks = 0;
  int64_t batch_max = 0;
  uint64_t claims = 0;
  uint64_t completions = 0;
  uint64_t distinct = 0;
  std::vector<std::vector<DispatchEntry>> batches;
};

DispatchBatchResult simulate_dispatch_batch(const std::vector<int>& costs, int lanes,
                                            const twill::dispatch::Policy& policy) {
  const int count = int(costs.size());
  if (count <= 0) fail("dispatch: empty batch");
  std::vector<int> order(static_cast<size_t>(count)), ordered(static_cast<size_t>(count));
  if (policy.cost_aware) {
    twill::dispatch::order_tasks(costs.data(), count, order.data());
  } else {
    for (int i = 0; i < count; ++i) order[size_t(i)] = i;
  }
  for (int i = 0; i < count; ++i) ordered[size_t(i)] = costs[size_t(order[size_t(i)])];
  const int64_t work = twill::dispatch::total_cost(ordered.data(), count);
  DispatchBatchResult result;
  if (twill::dispatch::use_serial_path(count, work, lanes, policy)) {
    int64_t t = 0;
    for (int slot = 0; slot < count; ++slot) {
      const int job = order[size_t(slot)];
      const int cost = ordered[size_t(slot)];
      result.entries.push_back(DispatchEntry{job, 0, t, t + cost});
      t += cost;
    }
    result.ticks = t;
    result.claims = 1;
  } else {
    std::vector<int64_t> busy(size_t(lanes), 0);
    int next = 0;
    int64_t now = 0;
    while (next < count) {
      for (int lane = 0; lane < lanes; ++lane) {
        if (busy[size_t(lane)] > now) continue;
        if (next >= count) break;
        int group = twill::dispatch::claim_group_size(ordered.data(), count, next, lanes, policy.grouping);
        if (group < 1) group = 1;
        if (group > count - next) group = count - next;
        int64_t t = now;
        for (int j = 0; j < group; ++j) {
          const int slot = next + j;
          const int job = order[size_t(slot)];
          const int cost = ordered[size_t(slot)];
          result.entries.push_back(DispatchEntry{job, lane, t, t + cost});
          t += cost;
        }
        next += group;
        busy[size_t(lane)] = t;
        ++result.claims;
      }
      if (next >= count) break;
      int64_t next_time = std::numeric_limits<int64_t>::max();
      for (int64_t b : busy)
        if (b > now && b < next_time) next_time = b;
      if (next_time == std::numeric_limits<int64_t>::max()) fail("dispatch: scheduler stalled");
      now = next_time;
    }
    result.ticks = 0;
    for (int64_t b : busy) result.ticks = std::max(result.ticks, b);
  }
  std::sort(result.entries.begin(), result.entries.end(), [](const DispatchEntry& a, const DispatchEntry& b) {
    if (a.end != b.end) return a.end < b.end;
    if (a.lane != b.lane) return a.lane < b.lane;
    return a.job < b.job;
  });
  return result;
}

DispatchScenarioResult simulate_dispatch_scenario(const DispatchScenario& scenario,
                                                  const twill::dispatch::Policy& policy) {
  DispatchScenarioResult out;
  out.batches.reserve(scenario.batches.size());
  std::vector<uint64_t> keys;
  for (size_t b = 0; b < scenario.batches.size(); ++b) {
    const std::vector<int>& costs = scenario.batches[b];
    DispatchBatchResult batch = simulate_dispatch_batch(costs, scenario.lanes, policy);
    out.ticks += batch.ticks;
    out.batch_max = std::max(out.batch_max, batch.ticks);
    out.claims += batch.claims;
    out.completions += batch.entries.size();
    std::vector<uint8_t> seen(costs.size(), 0);
    for (const DispatchEntry& entry : batch.entries) {
      if (entry.job < 0 || entry.job >= int(costs.size()) || seen[size_t(entry.job)])
        fail("dispatch: a job did not complete exactly once");
      seen[size_t(entry.job)] = 1;
      keys.push_back((uint64_t(b) << 32) | uint32_t(entry.job));
    }
    if (batch.entries.size() != costs.size()) fail("dispatch: a batch lost a completion");
    out.batches.push_back(std::move(batch.entries));
  }
  std::sort(keys.begin(), keys.end());
  out.distinct = uint64_t(std::unique(keys.begin(), keys.end()) - keys.begin());
  return out;
}

const DispatchScenario& find_scenario(const std::vector<DispatchScenario>& tape, const char* name,
                                      const char* case_name) {
  for (const DispatchScenario& scenario : tape)
    if (scenario.name == name) return scenario;
  fail("%s: the tape has no scenario %s", case_name, name);
}

class DispatchPlatform : public twill::NullPlatform {
 public:
  int max_voices() const override { return 64; }
};

struct DispatchDemoRender {
  std::vector<float> audio;
  std::vector<twill::perf::DispatchCaptureBatch> batches;
};

DispatchDemoRender render_dispatch_demo(int helpers, twill::perf::DispatchRecorder* recorder) {
  DispatchPlatform platform;
  twill::App app(platform);
  if (!app.start()) fail("dispatch: the demo app did not start");
  twill::Engine& engine = app.engine();
  engine.start_workers(helpers, nullptr, nullptr, true);
  if (recorder) engine.set_dispatch_recorder(recorder);
  const twill::Project project = app.project();
  engine.locate(twill::Tick(4 * project.bar_ticks()));
  engine.play();
  DispatchDemoRender out;
  out.audio.resize(size_t(kDispatchDemoFrames) * 2);
  for (int pos = 0; pos < kDispatchDemoFrames; pos += kDispatchBlock) {
    const int frames = std::min(kDispatchBlock, kDispatchDemoFrames - pos);
    engine.render(&out.audio[size_t(pos) * 2], frames);
  }
  app.stop();
  if (recorder) {
    engine.set_dispatch_recorder(nullptr);
    out.batches = recorder->batches();
  }
  return out;
}

void run_dispatch(const std::string& output_path, const std::string& tape_path, const std::string& demo_path,
                  const std::string& expected_path, const std::string& inject) {
  if (!inject.empty() && inject != "submission-order") fail("dispatch: unknown injection %s", inject.c_str());
  const std::vector<DispatchScenario> fixed_tape = read_dispatch_tape(tape_path, "dispatch");
  const std::vector<DispatchScenario> demo_tape = read_dispatch_tape(demo_path, "dispatch");
  if (demo_tape.size() != 1 || demo_tape[0].name != "demo" || demo_tape[0].lanes != 3)
    fail("dispatch: the demo tape must contain scenario demo lanes 3");
  const std::vector<std::string> names = {"imbalanced", "serial", "balanced", "single"};
  const std::vector<int> lanes = {3, 1, 3, 3};
  for (size_t i = 0; i < names.size(); ++i) {
    const DispatchScenario& scenario = find_scenario(fixed_tape, names[i].c_str(), "dispatch");
    if (scenario.lanes != lanes[i]) fail("dispatch: scenario %s has the wrong lane count", names[i].c_str());
  }
  if (fixed_tape.size() != names.size()) fail("dispatch: the fixed tape has unexpected scenarios");

  twill::dispatch::Policy candidate_policy = twill::dispatch::kProductionPolicy;
  if (inject == "submission-order") candidate_policy.cost_aware = false;

  std::vector<DispatchScenarioResult> ref_results, cand_results;
  for (size_t i = 0; i < names.size(); ++i) {
    const DispatchScenario& scenario = find_scenario(fixed_tape, names[i].c_str(), "dispatch");
    ref_results.push_back(simulate_dispatch_scenario(scenario, twill::dispatch::kReferencePolicy));
    cand_results.push_back(simulate_dispatch_scenario(scenario, candidate_policy));
  }
  const DispatchScenario& demo_scenario = demo_tape[0];
  ref_results.push_back(simulate_dispatch_scenario(demo_scenario, twill::dispatch::kReferencePolicy));
  cand_results.push_back(simulate_dispatch_scenario(demo_scenario, candidate_policy));
  std::vector<std::string> all_names = names;
  all_names.push_back("demo");

  twill::perf::DispatchRecorder recorder;
  const DispatchDemoRender parallel = render_dispatch_demo(2, &recorder);
  const DispatchDemoRender serial = render_dispatch_demo(0, nullptr);
  const bool audio_identical = parallel.audio == serial.audio;
  const uint64_t audio_hash = fnv1a(1469598103934665603ull, parallel.audio.data(), parallel.audio.size() * sizeof(float));
  const uint64_t serial_audio_hash =
      fnv1a(1469598103934665603ull, serial.audio.data(), serial.audio.size() * sizeof(float));
  uint64_t mix_hash = 1469598103934665603ull;
  uint64_t mix_events = 0;
  std::vector<const twill::perf::DispatchCaptureBatch*> captured;
  for (const twill::perf::DispatchCaptureBatch& batch : recorder.batches()) {
    if (batch.costs.empty()) continue;
    captured.push_back(&batch);
    for (int voice : batch.mix) {
      const int32_t value = voice;
      mix_hash = fnv1a(mix_hash, &value, sizeof value);
      ++mix_events;
    }
    const int32_t separator = -1;
    mix_hash = fnv1a(mix_hash, &separator, sizeof separator);
  }
  bool costs_match = captured.size() == demo_scenario.batches.size();
  bool order_match = true;
  for (size_t i = 0; i < captured.size(); ++i) {
    const twill::perf::DispatchCaptureBatch& batch = *captured[i];
    if (i >= demo_scenario.batches.size() || batch.costs != demo_scenario.batches[i]) costs_match = false;
    std::vector<int> order(batch.costs.size());
    twill::dispatch::order_tasks(batch.costs.data(), int(batch.costs.size()), order.data());
    if (order != batch.order) order_match = false;
  }

  std::string text = "twill-perf/dispatch/1\n";
  for (size_t i = 0; i < all_names.size(); ++i)
    text += "reference " + all_names[i] + "_ticks " + std::to_string(ref_results[i].ticks) + "\n";
  for (size_t i = 0; i < all_names.size(); ++i)
    text += "reference " + all_names[i] + "_batch_max_ticks " + std::to_string(ref_results[i].batch_max) + "\n";
  for (size_t i = 0; i < all_names.size(); ++i)
    text += "candidate " + all_names[i] + "_ticks " + std::to_string(cand_results[i].ticks) + "\n" +
            "candidate " + all_names[i] + "_batch_max_ticks " + std::to_string(cand_results[i].batch_max) + "\n" +
            "candidate " + all_names[i] + "_completions " + std::to_string(cand_results[i].completions) + "\n" +
            "candidate " + all_names[i] + "_distinct " + std::to_string(cand_results[i].distinct) + "\n" +
            "candidate " + all_names[i] + "_claims " + std::to_string(cand_results[i].claims) + "\n";
  text += "audio frames " + std::to_string(kDispatchDemoFrames) + "\n";
  text += "audio digest fnv1a64:" + hex64(audio_hash) + "\n";
  text += "audio serial digest fnv1a64:" + hex64(serial_audio_hash) + "\n";
  text += "audio identical " + std::to_string(audio_identical ? 1 : 0) + "\n";
  text += "mix digest fnv1a64:" + hex64(mix_hash) + "\n";
  text += "engine dispatch_batches " + std::to_string(captured.size()) + "\n";
  text += "engine demo_costs_match " + std::to_string(costs_match ? 1 : 0) + "\n";
  text += "engine order_match " + std::to_string(order_match ? 1 : 0) + "\n";
  for (size_t i = 0; i < all_names.size(); ++i) {
    for (size_t b = 0; b < cand_results[i].batches.size(); ++b) {
      for (const DispatchEntry& entry : cand_results[i].batches[b]) {
        text += "job " + all_names[i] + " " + std::to_string(b) + " " + std::to_string(entry.job) + " " +
                std::to_string(entry.lane) + " " + std::to_string(entry.start) + " " + std::to_string(entry.end) + "\n";
      }
    }
  }
  bool expected_ok = false;
  const std::string expected = read_text(expected_path, expected_ok);
  if (!expected_ok) fail("dispatch: the expected output %s is missing or unreadable", expected_path.c_str());
  if (inject.empty() && text != expected) fail("dispatch: the output does not match the expected output");

  Output output(output_path);
  output.text(text);
  output.close();

  std::vector<Count> counts;
  std::vector<Unit> units;
  auto add = [&](const char* name, uint64_t value, const char* unit) {
    counts.push_back(Count{name, value});
    units.push_back(Unit{name, unit});
  };
  for (size_t i = 0; i < all_names.size(); ++i) {
    const std::string prefix = "reference_" + all_names[i];
    add((prefix + "_ticks").c_str(), uint64_t(ref_results[i].ticks), "tick");
  }
  for (size_t i = 0; i < all_names.size(); ++i) {
    const std::string prefix = "reference_" + all_names[i];
    add((prefix + "_batch_max_ticks").c_str(), uint64_t(ref_results[i].batch_max), "tick");
  }
  for (size_t i = 0; i < all_names.size(); ++i) {
    const std::string name = all_names[i];
    add((name + "_ticks").c_str(), uint64_t(cand_results[i].ticks), "tick");
    add((name + "_batch_max_ticks").c_str(), uint64_t(cand_results[i].batch_max), "tick");
    add((name + "_completions").c_str(), cand_results[i].completions, "job");
    add((name + "_distinct").c_str(), cand_results[i].distinct, "job");
    add((name + "_claims").c_str(), cand_results[i].claims, "dispatch_claim");
  }
  uint64_t completions = 0;
  for (const DispatchScenarioResult& result : cand_results) completions += result.completions;
  add("audio_frames", uint64_t(parallel.audio.size() / 2), "frame");
  add("audio_identical", audio_identical ? 1u : 0u, "boolean");
  add("mix_events", mix_events, "voice");
  add("demo_batches", uint64_t(demo_scenario.batches.size()), "batch");
  add("engine_dispatch_batches", uint64_t(captured.size()), "batch");
  add("engine_demo_costs_match", costs_match ? 1u : 0u, "boolean");
  add("engine_order_match", order_match ? 1u : 0u, "boolean");
  add("ledger_entries", completions, "job");
  print_measurement("dispatch", units, counts, {}, output.bytes);
}

constexpr int kSubdivisionFrames = 76800;
constexpr int kSubdivisionBlock = 768;

struct SubdivisionBatchSpec {
  int blocks = 0;
  std::vector<int> voice_costs;
};

struct SubdivisionScenarioSpec {
  std::string name;
  std::vector<SubdivisionBatchSpec> batches;
};

struct SubdivisionMetricTotals {
  int64_t ticks = 0;
  int64_t idle = 0;
  int64_t sync = 0;
  int64_t useful = 0;
  int64_t claim_attempts = 0;
  int64_t completion_publications = 0;
  int64_t barrier_arrivals = 0;
  int64_t wake_notifications = 0;
  uint64_t ledger_entries = 0;
};

std::vector<SubdivisionScenarioSpec> read_subdivision_tape(const std::string& path) {
  bool ok = false;
  const std::string text = read_text(path, ok);
  if (!ok) fail("subdivision: the tape %s is missing or unreadable", path.c_str());
  std::vector<SubdivisionScenarioSpec> out;
  SubdivisionScenarioSpec* current = nullptr;
  for (const std::string& line : split_lines(text)) {
    if (!line.empty() && line[0] == '#') continue;
    const std::vector<std::string> parts = words(line);
    if (parts.empty()) continue;
    if (parts[0] == "scenario") {
      if (parts.size() != 2) fail("subdivision: bad scenario line: %s", line.c_str());
      for (const SubdivisionScenarioSpec& existing : out)
        if (existing.name == parts[1]) fail("subdivision: duplicate scenario %s", parts[1].c_str());
      out.push_back(SubdivisionScenarioSpec{parts[1], {}});
      current = &out.back();
    } else if (parts[0] == "batch") {
      if (!current || parts.size() < 4) fail("subdivision: bad batch line: %s", line.c_str());
      int blocks = 0, voices = 0;
      if (!parse_int(parts[1], blocks) || blocks <= 0) fail("subdivision: bad block count: %s", line.c_str());
      if (!parse_int(parts[2], voices) || voices <= 0) fail("subdivision: bad voice count: %s", line.c_str());
      if (parts.size() != size_t(voices + 3)) fail("subdivision: voice cost count mismatch: %s", line.c_str());
      SubdivisionBatchSpec batch;
      batch.blocks = blocks;
      batch.voice_costs.reserve(size_t(voices));
      for (int i = 0; i < voices; ++i) {
        int cost = 0;
        if (!parse_int(parts[size_t(i + 3)], cost) || cost <= 0 || cost % blocks != 0)
          fail("subdivision: bad voice cost: %s", line.c_str());
        batch.voice_costs.push_back(cost);
      }
      current->batches.push_back(std::move(batch));
    } else {
      fail("subdivision: bad tape line: %s", line.c_str());
    }
  }
  if (out.size() != 2) fail("subdivision: the tape must have dense and dry scenarios");
  for (const SubdivisionScenarioSpec& scenario : out) {
    if (scenario.name != "dense" && scenario.name != "dry")
      fail("subdivision: unexpected scenario %s", scenario.name.c_str());
    if (scenario.batches.size() != 100) fail("subdivision: scenario %s must have 100 batches", scenario.name.c_str());
    for (const SubdivisionBatchSpec& batch : scenario.batches) {
      if (batch.blocks != 64)
        fail("subdivision: unexpected batch span %d", batch.blocks);
      const int voices = int(batch.voice_costs.size());
      if ((scenario.name == "dense" && voices != 8) || (scenario.name == "dry" && voices != 16))
        fail("subdivision: scenario %s has %d voices", scenario.name.c_str(), voices);
    }
  }
  return out;
}

std::vector<twill::dispatch::SubdivisionJob> subdivision_jobs(const SubdivisionBatchSpec& batch) {
  std::vector<twill::dispatch::SubdivisionJob> jobs;
  jobs.reserve(batch.voice_costs.size() + 1);
  for (int cost : batch.voice_costs)
    jobs.push_back(twill::dispatch::SubdivisionJob{twill::dispatch::WorkKind::Voice, cost, batch.blocks, 0});
  const int voices = int(batch.voice_costs.size());
  jobs.push_back(twill::dispatch::SubdivisionJob{
      twill::dispatch::WorkKind::Mix, batch.blocks * voices * twill::dispatch::kMixVoiceBlockTickCost, batch.blocks,
      voices});
  return jobs;
}

std::string validate_subdivision_batch(const std::vector<twill::dispatch::SubdivisionJob>& jobs, int lanes,
                                       const twill::dispatch::SubdivisionBatchResult& result) {
  const size_t job_count = jobs.size();
  std::vector<std::vector<bool>> covered(job_count);
  for (size_t j = 0; j < job_count; ++j) covered[j].assign(size_t(jobs[j].blocks), false);
  std::vector<int64_t> job_cost(job_count, 0);
  std::vector<std::vector<twill::dispatch::SubjobLedgerEntry>> lane_entries(static_cast<size_t>(lanes));
  int64_t max_voice_end = 0;
  int64_t useful = 0;
  for (const twill::dispatch::SubjobLedgerEntry& entry : result.ledger) {
    if (entry.job < 0 || entry.job >= int(job_count)) return "subdivision: ledger entry names an unknown job";
    if (entry.kind != jobs[size_t(entry.job)].kind) return "subdivision: ledger entry has the wrong kind";
    if (entry.lane < 0 || entry.lane >= lanes) return "subdivision: ledger entry has an invalid lane";
    if (entry.block_start < 0 || entry.block_count <= 0 ||
        entry.block_start + entry.block_count > jobs[size_t(entry.job)].blocks)
      return "subdivision: ledger entry has an invalid block range";
    if (entry.cost <= 0 || entry.end - entry.start != entry.cost || entry.start < 0 || entry.end > result.ticks)
      return "subdivision: ledger entry has an invalid interval";
    for (int b = entry.block_start; b < entry.block_start + entry.block_count; ++b) {
      if (covered[size_t(entry.job)][size_t(b)]) return "subdivision: duplicate completion in ledger";
      covered[size_t(entry.job)][size_t(b)] = true;
    }
    job_cost[size_t(entry.job)] += entry.cost;
    useful += entry.cost;
    lane_entries[size_t(entry.lane)].push_back(entry);
    if (entry.kind == twill::dispatch::WorkKind::Mix) {
      const int expect = entry.block_count * jobs[size_t(entry.job)].voices * twill::dispatch::kMixVoiceBlockTickCost;
      if (entry.cost != expect) return "subdivision: mix subjob cost does not match its primitives";
      if (entry.start < max_voice_end) return "subdivision: mix subjob runs before its voice dependency";
    } else {
      max_voice_end = std::max(max_voice_end, entry.end);
    }
  }
  for (size_t j = 0; j < job_count; ++j) {
    for (bool seen : covered[j])
      if (!seen) return "subdivision: omitted job completion in ledger";
    if (job_cost[j] != jobs[j].cost) return "subdivision: ledger cost does not match the job";
  }
  for (int lane = 0; lane < lanes; ++lane) {
    auto& entries = lane_entries[size_t(lane)];
    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
      if (a.start != b.start) return a.start < b.start;
      return a.end < b.end;
    });
    for (size_t i = 1; i < entries.size(); ++i)
      if (entries[i].start < entries[i - 1].end) return "subdivision: lane entries overlap";
  }
  if (useful != result.useful) return "subdivision: useful work count does not match the ledger";
  if (result.idle != int64_t(lanes) * result.ticks - result.useful)
    return "subdivision: idle lane-ticks are inconsistent";
  if (result.sync != result.claim_attempts + result.completion_publications + result.barrier_arrivals +
                          result.wake_notifications)
    return "subdivision: synchronization count is inconsistent";
  return {};
}

SubdivisionMetricTotals simulate_subdivision_scenario(const SubdivisionScenarioSpec& scenario, int lanes,
                                                      twill::dispatch::ScheduleKind kind,
                                                      std::string* ledger_text, const char* inject) {
  SubdivisionMetricTotals out;
  for (size_t b = 0; b < scenario.batches.size(); ++b) {
    const std::vector<twill::dispatch::SubdivisionJob> jobs = subdivision_jobs(scenario.batches[b]);
    twill::dispatch::SubdivisionBatchResult result =
        twill::dispatch::schedule_subdivision_batch(jobs.data(), int(jobs.size()), lanes, kind);
    if (inject && std::string(inject) == "duplicate-completion" && kind == twill::dispatch::ScheduleKind::Subdivision &&
        b == 0 && !result.ledger.empty()) {
      result.ledger.push_back(result.ledger.front());
      result.ledger.back().lane = (result.ledger.back().lane + 1) % lanes;
    }
    if (inject && std::string(inject) == "omitted-job" && kind == twill::dispatch::ScheduleKind::Subdivision && b == 0) {
      const int drop = result.ledger.empty() ? -1 : result.ledger.front().job;
      result.ledger.erase(std::remove_if(result.ledger.begin(), result.ledger.end(),
                                         [drop](const auto& e) { return e.job == drop; }),
                          result.ledger.end());
    }
    const std::string error = validate_subdivision_batch(jobs, lanes, result);
    if (!error.empty()) fail("%s", error.c_str());
    out.ticks += result.ticks;
    out.idle += result.idle;
    out.sync += result.sync;
    out.useful += result.useful;
    out.claim_attempts += result.claim_attempts;
    out.completion_publications += result.completion_publications;
    out.barrier_arrivals += result.barrier_arrivals;
    out.wake_notifications += result.wake_notifications;
    out.ledger_entries += result.ledger.size();
    if (ledger_text) {
      for (const twill::dispatch::SubjobLedgerEntry& entry : result.ledger) {
        *ledger_text += "reference " + scenario.name + " " + std::to_string(lanes) + " " + std::to_string(b) + " " +
                        (entry.kind == twill::dispatch::WorkKind::Voice ? "voice" : "mix") + " " +
                        std::to_string(entry.job) + " " + std::to_string(entry.lane) + " " +
                        std::to_string(entry.block_start) + " " + std::to_string(entry.block_count) + " " +
                        std::to_string(entry.cost) + " " + std::to_string(entry.start) + " " +
                        std::to_string(entry.end) + "\n";
      }
    }
  }
  return out;
}

SubdivisionMetricTotals subdivision_lower_bound(const SubdivisionScenarioSpec& scenario, int lanes) {
  SubdivisionMetricTotals out;
  for (const SubdivisionBatchSpec& batch : scenario.batches) {
    const int voices = int(batch.voice_costs.size());
    int64_t voice_total = 0;
    int max_voice = 0;
    for (int cost : batch.voice_costs) {
      voice_total += cost;
      max_voice = std::max(max_voice, cost);
    }
    const int64_t mix = int64_t(batch.blocks) * voices * twill::dispatch::kMixVoiceBlockTickCost;
    const int64_t useful = voice_total + mix;
    const int64_t work_bound = (useful + lanes - 1) / lanes;
    const int64_t critical_bound = max_voice + int64_t(voices) * twill::dispatch::kMixVoiceBlockTickCost;
    out.useful += useful;
    out.ticks += std::max(work_bound, critical_bound);
  }
  return out;
}

struct SubdivisionSample {
  twill::SampleData data;
  SubdivisionSample() {
    data.name = "subdivision-sample";
    data.frames = 2048;
    data.source_rate = 48000;
    data.source_channels = 1;
    data.channels = 1;
    data.pcm.resize(size_t(data.frames));
    for (int i = 0; i < data.frames; ++i) data.pcm[size_t(i)] = int16_t(((i * 7919 + 12345) % 6001) - 3000);
  }
};

twill::Track subdivision_macro_track(int engine, int voices, float level) {
  twill::Track t;
  t.instrument = twill::InstrumentType::Macro;
  t.voices = voices;
  t.macro.engine = engine;
  t.level = level;
  return t;
}

twill::Track subdivision_sampler_track(float level) {
  twill::Track t;
  t.instrument = twill::InstrumentType::Sampler;
  t.voices = 1;
  t.level = level;
  t.sampler.mode = twill::SamplerMode::Single;
  t.sampler.sample = "subdivision-sample";
  t.sampler.loop = twill::LoopMode::Forward;
  t.sampler.loop_start = 0;
  t.sampler.loop_end = 1;
  return t;
}

struct SubdivisionProject {
  twill::Project project;
  std::vector<std::pair<int, uint8_t>> notes;
};

SubdivisionProject make_subdivision_dense_project() {
  SubdivisionProject out;
  out.project.name = "Subdivision dense voices";
  out.project.tempo = 120;
  out.project.tracks.push_back(subdivision_macro_track(19, 1, 0.05f));
  out.project.tracks.push_back(subdivision_macro_track(6, 1, 0.05f));
  out.project.tracks.push_back(subdivision_macro_track(13, 2, 0.05f));
  out.project.tracks.push_back(subdivision_macro_track(8, 1, 0.05f));
  out.project.tracks.push_back(subdivision_macro_track(11, 1, 0.05f));
  out.project.tracks.push_back(subdivision_sampler_track(0.05f));
  out.project.tracks.push_back(subdivision_sampler_track(0.05f));
  out.notes = {{0, 60}, {1, 60}, {2, 60}, {2, 64}, {3, 60}, {4, 60}, {5, 60}, {6, 60}};
  return out;
}

SubdivisionProject make_subdivision_dry_project() {
  SubdivisionProject out;
  out.project.name = "Subdivision dry mix";
  out.project.tempo = 120;
  for (int i = 0; i < 16; ++i) {
    out.project.tracks.push_back(subdivision_sampler_track(0.01f));
    out.notes.push_back({i, 60});
  }
  return out;
}

struct SubdivisionRender {
  std::vector<float> audio;
  std::vector<twill::perf::DispatchCaptureBatch> batches;
};

SubdivisionRender render_subdivision_project(const SubdivisionProject& setup, const twill::SampleData* sample,
                                             int helpers, twill::perf::DispatchRecorder* recorder) {
  twill::Engine engine(64);
  engine.start_workers(helpers, nullptr, nullptr, true);
  if (recorder) engine.set_dispatch_recorder(recorder);
  auto resolver = [sample](const std::string& name) { return name == sample->name ? sample : nullptr; };
  engine.submit(twill::build_snapshot(setup.project, twill::kMaxTracks, 1, resolver));
  for (const auto& note : setup.notes) engine.live_note(note.first, note.second, 100);
  SubdivisionRender out;
  out.audio.resize(size_t(kSubdivisionFrames) * 2);
  for (int pos = 0; pos < kSubdivisionFrames; pos += kSubdivisionBlock) {
    const int frames = std::min(kSubdivisionBlock, kSubdivisionFrames - pos);
    engine.render(&out.audio[size_t(pos) * 2], frames);
  }
  if (recorder) {
    engine.set_dispatch_recorder(nullptr);
    for (const auto& batch : recorder->batches())
      if (!batch.costs.empty()) out.batches.push_back(batch);
  }
  return out;
}

uint64_t division_mix_digest(const std::vector<twill::perf::DispatchCaptureBatch>& batches) {
  uint64_t hash = 1469598103934665603ull;
  for (const auto& batch : batches) {
    for (int voice : batch.mix) {
      const int32_t value = voice;
      hash = fnv1a(hash, &value, sizeof value);
    }
    const int32_t separator = -1;
    hash = fnv1a(hash, &separator, sizeof separator);
  }
  return hash;
}

void run_subdivision(const std::string& output_path, const std::string& tape_path,
                     const std::string& expected_path, const std::string& inject) {
  if (!inject.empty() && inject != "at-limit" && inject != "over-tick" && inject != "over-idle" &&
      inject != "over-sync" && inject != "duplicate-completion" && inject != "omitted-job" &&
      inject != "altered-sample")
    fail("subdivision: unknown injection %s", inject.c_str());
  const std::vector<SubdivisionScenarioSpec> tape = read_subdivision_tape(tape_path);
  const SubdivisionScenarioSpec* dense_ptr = nullptr;
  const SubdivisionScenarioSpec* dry_ptr = nullptr;
  for (const SubdivisionScenarioSpec& scenario : tape) {
    if (scenario.name == "dense") dense_ptr = &scenario;
    if (scenario.name == "dry") dry_ptr = &scenario;
  }
  if (!dense_ptr || !dry_ptr) fail("subdivision: the tape is missing a scenario");
  const SubdivisionScenarioSpec& dense = *dense_ptr;
  const SubdivisionScenarioSpec& dry = *dry_ptr;

  std::string reference_text;
  SubdivisionMetricTotals ref[2][2];
  SubdivisionMetricTotals bound[2][2];
  const SubdivisionScenarioSpec* scenarios[2] = {&dense, &dry};
  const int lane_counts[2] = {3, 6};
  for (int s = 0; s < 2; ++s) {
    for (int l = 0; l < 2; ++l) {
      ref[s][l] = simulate_subdivision_scenario(*scenarios[s], lane_counts[l], twill::dispatch::ScheduleKind::Merged,
                                               &reference_text, nullptr);
      bound[s][l] = subdivision_lower_bound(*scenarios[s], lane_counts[l]);
    }
  }

  SubdivisionMetricTotals cand[2][2];
  for (int s = 0; s < 2; ++s)
    for (int l = 0; l < 2; ++l)
      cand[s][l] = simulate_subdivision_scenario(*scenarios[s], lane_counts[l],
                                                 twill::dispatch::ScheduleKind::Subdivision, nullptr, inject.c_str());

  SubdivisionMetricTotals serial_cand = simulate_subdivision_scenario(dense, 1, twill::dispatch::ScheduleKind::Subdivision,
                                                                      nullptr, nullptr);
  if (serial_cand.ticks != serial_cand.useful || serial_cand.sync != 0)
    fail("subdivision: the serial fallback did not run serially");
  SubdivisionMetricTotals missing_helper = simulate_subdivision_scenario(dry, 2, twill::dispatch::ScheduleKind::Subdivision,
                                                                         nullptr, nullptr);
  int uneven_tiles = 0;
  for (int s = 0; s < 2; ++s) {
    for (int l = 0; l < 2; ++l) {
      for (const SubdivisionBatchSpec& batch : scenarios[s]->batches) {
        const int tiles = twill::dispatch::mix_tile_count(batch.blocks, lane_counts[l]);
        const int first = twill::dispatch::mix_tile_blocks(batch.blocks, lane_counts[l], 0);
        bool uneven = false;
        for (int t = 1; t < tiles; ++t)
          if (twill::dispatch::mix_tile_blocks(batch.blocks, lane_counts[l], t) != first) uneven = true;
        if (uneven) ++uneven_tiles;
      }
    }
  }
  if (uneven_tiles == 0) fail("subdivision: no workload has uneven final tile groups");

  const SubdivisionSample sample;
  twill::perf::DispatchRecorder parallel_recorder, serial_recorder, six_recorder;
  const SubdivisionProject dense_project = make_subdivision_dense_project();
  const SubdivisionProject dry_project = make_subdivision_dry_project();
  const SubdivisionRender dense_parallel = render_subdivision_project(dense_project, &sample.data, 2, &parallel_recorder);
  const SubdivisionRender dense_serial = render_subdivision_project(dense_project, &sample.data, 0, &serial_recorder);
  const SubdivisionRender dense_six = render_subdivision_project(dense_project, &sample.data, 5, &six_recorder);
  const SubdivisionRender dense_missing = render_subdivision_project(dense_project, &sample.data, 1, nullptr);
  twill::perf::DispatchRecorder dry_parallel_recorder;
  const SubdivisionRender dry_parallel = render_subdivision_project(dry_project, &sample.data, 2, &dry_parallel_recorder);
  const SubdivisionRender dry_serial = render_subdivision_project(dry_project, &sample.data, 0, nullptr);
  const SubdivisionRender dry_six = render_subdivision_project(dry_project, &sample.data, 5, nullptr);
  const SubdivisionRender dry_missing = render_subdivision_project(dry_project, &sample.data, 1, nullptr);
  const bool audio_identical = dense_parallel.audio == dense_serial.audio && dry_parallel.audio == dry_serial.audio &&
                               dense_six.audio == dense_serial.audio && dry_six.audio == dry_serial.audio &&
                               dense_missing.audio == dense_serial.audio && dry_missing.audio == dry_serial.audio;
  if (!audio_identical) fail("subdivision: parallel and serial audio differ");
  const auto matches_tape = [](const std::vector<twill::perf::DispatchCaptureBatch>& captured,
                               const SubdivisionScenarioSpec& scenario) {
    if (captured.size() != scenario.batches.size()) return false;
    for (size_t i = 0; i < captured.size(); ++i)
      if (captured[i].blocks != scenario.batches[i].blocks ||
          captured[i].costs != scenario.batches[i].voice_costs)
        return false;
    return true;
  };
  const bool tape_match = matches_tape(parallel_recorder.batches(), dense) &&
                          matches_tape(dry_parallel_recorder.batches(), dry) &&
                          matches_tape(six_recorder.batches(), dense);
  if (!tape_match) fail("subdivision: production capture does not match the frozen tape");
  const uint64_t mix_parallel = division_mix_digest(parallel_recorder.batches());
  const uint64_t mix_dry = division_mix_digest(dry_parallel_recorder.batches());
  const uint64_t mix_six = division_mix_digest(six_recorder.batches());
  const uint64_t mix_serial_dense = division_mix_digest(serial_recorder.batches());
  if (mix_parallel != mix_serial_dense || mix_parallel != mix_six || mix_dry == 0)
    fail("subdivision: mix order digest does not match serial rendering");

  std::string text = "twill-perf/subdivision/1\n";
  text += reference_text;
  for (int s = 0; s < 2; ++s)
    for (int l = 0; l < 2; ++l)
      text += "bound " + scenarios[s]->name + " " + std::to_string(lane_counts[l]) + " ticks " +
              std::to_string(bound[s][l].ticks) + " useful " + std::to_string(bound[s][l].useful) + "\n";
  text += "audio frames " + std::to_string(kSubdivisionFrames) + "\n";
  const uint64_t audio_hash_parallel =
      fnv1a(1469598103934665603ull, dense_parallel.audio.data(), dense_parallel.audio.size() * sizeof(float));
  uint64_t audio_hash_serial =
      fnv1a(1469598103934665603ull, dense_serial.audio.data(), dense_serial.audio.size() * sizeof(float));
  uint64_t dry_hash = fnv1a(1469598103934665603ull, dry_parallel.audio.data(), dry_parallel.audio.size() * sizeof(float));
  uint64_t audio_hash = audio_hash_parallel;
  audio_hash = fnv1a(audio_hash, &dry_hash, sizeof dry_hash);
  if (inject == "altered-sample") {
    uint32_t bits = 0;
    std::memcpy(&bits, &audio_hash, sizeof bits);
    bits ^= 1u;
    std::memcpy(&audio_hash, &bits, sizeof bits);
  }
  text += "audio digest fnv1a64:" + hex64(audio_hash) + "\n";
  text += "audio serial digest fnv1a64:" + hex64(audio_hash_serial) + "\n";
  text += "mix digest fnv1a64:" + hex64(mix_parallel) + "\n";
  text += "audio identical " + std::to_string(audio_identical ? 1 : 0) + "\n";
  bool expected_ok = false;
  const std::string expected = read_text(expected_path, expected_ok);
  if (!expected_ok) fail("subdivision: the expected output %s is missing or unreadable", expected_path.c_str());
  if (inject.empty() && text != expected) fail("subdivision: the output does not match the expected output");

  Output output(output_path);
  output.text(text);
  output.close();

  std::vector<Count> counts;
  std::vector<Unit> units;
  auto add = [&](const std::string& name, uint64_t value, const char* unit) {
    counts.push_back(Count{name, value});
    units.push_back(Unit{name, unit});
  };
  auto key = [](int s, int l) { return std::string(s == 0 ? "dense" : "dry") + (l == 0 ? "3" : "6"); };
  for (int s = 0; s < 2; ++s) {
    for (int l = 0; l < 2; ++l) {
      const std::string prefix = "reference_" + key(s, l);
      add(prefix + "_ticks", uint64_t(ref[s][l].ticks), "tick");
      add(prefix + "_idle", uint64_t(ref[s][l].idle), "lane_tick");
      add(prefix + "_sync", uint64_t(ref[s][l].sync), "sync_event");
      add(prefix + "_claims", uint64_t(ref[s][l].claim_attempts), "claim_attempt");
      add(prefix + "_publications", uint64_t(ref[s][l].completion_publications), "completion_publication");
      add(prefix + "_barriers", uint64_t(ref[s][l].barrier_arrivals), "barrier_arrival");
      add(prefix + "_wakes", uint64_t(ref[s][l].wake_notifications), "wake_notification");
      add("bound_" + key(s, l) + "_ticks", uint64_t(bound[s][l].ticks), "tick");
    }
  }
  const int limit_ticks = 70;
  const int limit_idle = 50;
  const int limit_sync = 50;
  for (int s = 0; s < 2; ++s) {
    for (int l = 0; l < 2; ++l) {
      const std::string prefix = key(s, l);
      int64_t ticks = cand[s][l].ticks;
      int64_t idle = cand[s][l].idle;
      int64_t sync = cand[s][l].sync;
      if (inject == "at-limit" || inject == "over-tick" || inject == "over-idle" || inject == "over-sync") {
        ticks = (ref[s][l].ticks * limit_ticks) / 100 + (inject == "over-tick" ? 1 : 0);
        idle = (ref[s][l].idle * limit_idle) / 100 + (inject == "over-idle" ? 1 : 0);
        sync = (ref[s][l].sync * limit_sync) / 100 + (inject == "over-sync" ? 1 : 0);
      }
      add(prefix + "_ticks", uint64_t(ticks), "tick");
      add(prefix + "_idle", uint64_t(idle), "lane_tick");
      add(prefix + "_sync", uint64_t(sync), "sync_event");
      add(prefix + "_candidate_claims", uint64_t(cand[s][l].claim_attempts), "claim_attempt");
      add(prefix + "_candidate_publications", uint64_t(cand[s][l].completion_publications), "completion_publication");
      add(prefix + "_candidate_barriers", uint64_t(cand[s][l].barrier_arrivals), "barrier_arrival");
      add(prefix + "_candidate_wakes", uint64_t(cand[s][l].wake_notifications), "wake_notification");
      add(prefix + "_ledger", uint64_t(cand[s][l].ledger_entries), "ledger_entry");
    }
  }
  add("audio_frames", uint64_t(kSubdivisionFrames), "frame");
  add("audio_identical", audio_identical ? 1u : 0u, "boolean");
  uint64_t mix_events = 0;
  for (const auto& batch : dry_parallel_recorder.batches()) mix_events += batch.mix.size();
  add("mix_events", mix_events, "voice");
  add("engine_batches", uint64_t(parallel_recorder.batches().size()), "batch");
  add("engine_tape_match", tape_match ? 1u : 0u, "boolean");
  add("serial_fallback_ticks", uint64_t(serial_cand.ticks), "tick");
  add("missing_helper_valid", missing_helper.ledger_entries > 0 ? 1u : 0u, "boolean");
  add("uneven_tile_batches", uint64_t(uneven_tiles), "batch");
  add("reference_ledger_entries", uint64_t(ref[0][0].ledger_entries + ref[0][1].ledger_entries +
                                           ref[1][0].ledger_entries + ref[1][1].ledger_entries),
      "ledger_entry");
  add("candidate_ledger_entries", uint64_t(cand[0][0].ledger_entries + cand[0][1].ledger_entries +
                                           cand[1][0].ledger_entries + cand[1][1].ledger_entries),
      "ledger_entry");
  print_measurement("subdivision", units, counts, {}, output.bytes);
}

std::vector<uint8_t> read_pcm(const std::string& path) {
  std::vector<uint8_t> bytes;
  if (!read_file(path, bytes)) fail("audio-kernel: the PCM %s is missing or unreadable", path.c_str());
  if (bytes.size() % (2 * size_t(kAudioChannels)) != 0) fail("audio-kernel: the PCM size is not stereo frames");
  return bytes;
}

struct GuestManifest {
  std::string elf;
  std::string engine_elf;
  uint64_t begin = 0;
  std::string plugin;
  uint64_t start = 0;
  uint64_t end = 0;
  uint64_t stop = 0;
  std::string guards;
};

GuestManifest read_manifest(const std::string& path) {
  std::vector<uint8_t> bytes;
  if (!read_file(path, bytes)) infra("audio-kernel: the guest manifest %s is missing", path.c_str());
  GuestManifest manifest;
  for (const std::string& line : split_lines(std::string(bytes.begin(), bytes.end()))) {
    const size_t equals = line.find('=');
    if (equals == std::string::npos) continue;
    const std::string key = line.substr(0, equals), value = line.substr(equals + 1);
    if (key == "elf") manifest.elf = value;
    else if (key == "engine_elf") manifest.engine_elf = value;
    else if (key == "plugin") manifest.plugin = value;
    else if (key == "start") manifest.start = std::strtoull(value.c_str(), nullptr, 0);
    else if (key == "end") manifest.end = std::strtoull(value.c_str(), nullptr, 0);
    else if (key == "begin") manifest.begin = std::strtoull(value.c_str(), nullptr, 0);
    else if (key == "stop") manifest.stop = std::strtoull(value.c_str(), nullptr, 0);
    else if (key == "guard") manifest.guards += ",guard=" + value;
  }
  if (manifest.elf.empty() || manifest.plugin.empty() || manifest.end <= manifest.start)
    infra("audio-kernel: the guest manifest %s is incomplete", path.c_str());
  return manifest;
}

uint64_t run_guest(const std::string& manifest_path, std::string& digest_out, std::string* full_output = nullptr,
                    bool allow_missing_digest = false, uint64_t* guard_reads = nullptr) {
  const GuestManifest manifest = read_manifest(manifest_path);
  if (guard_reads && manifest.guards.empty()) infra("%s: the guest manifest has no guards", manifest_path.c_str());
  const std::string stdout_path = manifest_path + ".guest-out";
  const std::string stderr_path = manifest_path + ".guest-err";
  const std::string count_path = manifest_path + ".guest-count";
  const std::string plugin_arg = manifest.plugin + ",start=0x" + hex64(manifest.start) + ",end=0x" +
                                 hex64(manifest.end) + ",begin=0x" + hex64(manifest.begin) + ",stop=0x" + hex64(manifest.stop) + ",out=" + count_path +
                                 manifest.guards;

  std::remove(stdout_path.c_str());
  std::remove(stderr_path.c_str());
  std::remove(count_path.c_str());
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, stdout_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, stderr_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);

  std::vector<std::string> owned = {"qemu-system-arm", "-M", "virt", "-cpu", "cortex-a15", "-smp", "1",
                                    "-nodefaults", "-nographic", "-monitor", "none", "-semihosting-config",
                                    "enable=on,target=native", "-kernel", manifest.elf, "-plugin", plugin_arg};
  std::vector<char*> argv;
  for (std::string& arg : owned) argv.push_back(const_cast<char*>(arg.c_str()));
  argv.push_back(nullptr);

  pid_t pid = 0;
  const int spawned = posix_spawnp(&pid, "qemu-system-arm", &actions, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&actions);
  if (spawned != 0) infra("audio-kernel: cannot run qemu-system-arm: %s", std::strerror(spawned));
  int status = 0;
  if (waitpid(pid, &status, 0) < 0) infra("audio-kernel: waitpid failed: %s", std::strerror(errno));

  bool ok = false;
  bool out_ok = false, err_ok = false;
  const std::string guest_out = read_text(stdout_path, out_ok);
  const std::string guest_err = read_text(stderr_path, err_ok);
  std::remove(stdout_path.c_str());
  std::remove(stderr_path.c_str());
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    const std::string detail = guest_err + guest_out;
    infra("audio-kernel: the guest failed: %s", detail.c_str());
  }
  if (!out_ok && !err_ok) infra("audio-kernel: cannot read the guest output");

  if (full_output) *full_output = guest_out + "\n" + guest_err;
  size_t at = guest_err.find("guest_digest=");
  const std::string* source = &guest_err;
  if (at == std::string::npos) {
    at = guest_out.find("guest_digest=");
    source = &guest_out;
  }
  if (at == std::string::npos) {
    if (allow_missing_digest) {
      digest_out.clear();
      std::remove(count_path.c_str());
      return 0;
    }
    infra("audio-kernel: the guest printed no digest");
  }
  digest_out = source->substr(at + 13, 16);
  if (digest_out.size() != 16) infra("audio-kernel: the guest digest is malformed: %s", source->c_str());

  const std::string count_text = read_text(count_path, ok);
  std::remove(count_path.c_str());
  if (!ok) infra("audio-kernel: the instruction counter wrote nothing");
  char* end = nullptr;
  const uint64_t instructions = std::strtoull(count_text.c_str(), &end, 10);
  if (end == count_text.c_str()) infra("audio-kernel: the instruction count is malformed");
  if (instructions == 0) infra("audio-kernel: the plugin counted no instructions in the marked region");
  if (guard_reads) {
    const char* text = end;
    *guard_reads = std::strtoull(text, &end, 10);
    if (end == text) infra("%s: the guard read count is malformed", manifest_path.c_str());
  }
  return instructions;
}

void run_audio_kernel(const std::string& output_path, const std::string& pcm_path, const std::string& guest_path,
                      const std::string& inject) {
  if (guest_path.empty()) infra("audio-kernel: no guest manifest was given");
  const std::vector<uint8_t> pcm_bytes = read_pcm(pcm_path);
  const size_t pcm_frames = pcm_bytes.size() / (2 * size_t(kAudioChannels));
  if (pcm_frames < size_t(kAudioPos + kAudioFrames * kAudioInc) + 2)
    fail("audio-kernel: the PCM is too short for the fixed window");

  std::vector<int16_t> pcm(pcm_bytes.size() / 2);
  for (size_t i = 0; i < pcm.size(); ++i)
    pcm[i] = int16_t(uint16_t(pcm_bytes[2 * i] | (uint16_t(pcm_bytes[2 * i + 1]) << 8)));

  const size_t frames = size_t(kAudioFrames);
  std::vector<float> left(frames), right(frames);
  double position = kAudioPos;
  const int rendered =
      twill::render_sample_run(pcm.data(), kAudioChannels, position, kAudioInc, left.data(), right.data(), int(frames));

  std::string guest_digest;
  const uint64_t instructions = run_guest(guest_path, guest_digest);
  uint64_t host_digest = fnv1a(1469598103934665603ull, left.data(), left.size() * sizeof(float));
  host_digest = fnv1a(host_digest, right.data(), right.size() * sizeof(float));
  const std::string host_hex = hex64(host_digest);
  if (host_hex != guest_digest)
    fail("audio-kernel: the guest digest %s does not match the host digest %s", guest_digest.c_str(), host_hex.c_str());

  if (inject == "altered-sample") {
    uint32_t bits;
    std::memcpy(&bits, &left[37], sizeof bits);
    bits ^= 1u;
    std::memcpy(&left[37], &bits, sizeof bits);
  }

  Output output(output_path);
  output.text("twill-perf/audio-kernel/1\n");
  output.text("guest_digest=" + guest_digest + "\n");
  output.u32(uint32_t(left.size()));
  output.write(left.data(), left.size() * sizeof(float));
  output.write(right.data(), right.size() * sizeof(float));
  output.close();

  const std::vector<Count> counts = {
      {"host_frames", uint64_t(rendered)},
      {"guest_instructions", instructions},
  };
  const std::vector<Unit> units = {
      {"host_frames", "frame"},
      {"guest_instructions", "guest_arm_instruction"},
  };
  const std::vector<Input> inputs = {{"pcm", hex_digest(pcm_bytes.data(), pcm_bytes.size())}};
  print_measurement("audio-kernel", units, counts, inputs, output.bytes);
}


std::string pluck_token(const std::string& text, const char* key) {
  const std::string name(key);
  size_t pos = 0;
  while ((pos = text.find(name, pos)) != std::string::npos) {
    const bool left_ok = pos == 0 || text[pos - 1] == ' ' || text[pos - 1] == '\n' || text[pos - 1] == '\t';
    const size_t after = pos + name.size();
    if (left_ok && after < text.size() && text[after] == '=') {
      size_t end = after + 1;
      while (end < text.size() && text[end] != ' ' && text[end] != '\n' && text[end] != '\r' && text[end] != '\t') ++end;
      return text.substr(after + 1, end - after - 1);
    }
    pos = after;
  }
  return "";
}

void run_engine_guest(const std::string& manifest_path) {
  const GuestManifest manifest = read_manifest(manifest_path);
  if (manifest.engine_elf.empty()) fail("pluck: the guest manifest has no engine guest: %s", manifest_path.c_str());
  const std::string stdout_path = manifest_path + ".engine-out";
  const std::string stderr_path = manifest_path + ".engine-err";
  std::remove(stdout_path.c_str());
  std::remove(stderr_path.c_str());
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, stdout_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, stderr_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
  std::vector<std::string> owned = {"qemu-system-arm", "-M", "virt", "-cpu", "cortex-a15", "-smp", "1",
                                    "-nodefaults", "-nographic", "-monitor", "none", "-semihosting-config",
                                    "enable=on,target=native", "-kernel", manifest.engine_elf};
  std::vector<char*> argv;
  for (std::string& arg : owned) argv.push_back(const_cast<char*>(arg.c_str()));
  argv.push_back(nullptr);
  pid_t pid = 0;
  const int spawned = posix_spawnp(&pid, "qemu-system-arm", &actions, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&actions);
  if (spawned != 0) infra("pluck: cannot run qemu-system-arm: %s", std::strerror(spawned));
  int status = 0;
  if (waitpid(pid, &status, 0) < 0) infra("pluck: waitpid failed: %s", std::strerror(errno));
  bool out_ok = false, err_ok = false;
  const std::string guest_out = read_text(stdout_path, out_ok);
  const std::string guest_err = read_text(stderr_path, err_ok);
  std::remove(stdout_path.c_str());
  std::remove(stderr_path.c_str());
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    const std::string detail = guest_err + guest_out;
    fail("pluck: the engine guest failed: %s", detail.c_str());
  }
  if (!out_ok && !err_ok) fail("pluck: cannot read the engine guest output");
  const std::string output = guest_err + "\n" + guest_out;
  if (pluck_token(output, "pluck_engine_ok") != "1")
    fail("pluck: the engine guest self-check failed: %s", output.c_str());
}

uint64_t pluck_counter(const std::string& text, const char* key, bool& ok) {
  const std::string value = pluck_token(text, key);
  if (value.empty()) {
    ok = false;
    return 0;
  }
  errno = 0;
  char* end = nullptr;
  const unsigned long long parsed = std::strtoull(value.c_str(), &end, 10);
  if (errno != 0 || end != value.c_str() + value.size()) {
    ok = false;
    return 0;
  }
  return uint64_t(parsed);
}

void run_pluck(const std::string& output_path, const std::string& tape_path, const std::string& expected_path,
               const std::string& guest_path, const std::string& inject) {
  if (!inject.empty() && inject != "altered-sample" && inject != "over-budget-instructions" &&
      inject != "over-limit-scalar-grids" && inject != "missing-grid" &&
      inject != "post-merge-at-limit" && inject != "post-merge-over-limit" &&
      inject != "over-strict-scalar-grids")
    fail("pluck: unknown injection %s", inject.c_str());
  if (guest_path.empty()) infra("pluck: no guest manifest was given");
  std::vector<uint8_t> tape;
  if (!read_file(tape_path, tape)) fail("pluck: the tape %s is missing or unreadable", tape_path.c_str());
  uint32_t count = 0;
  if (!twill::perf_case::pluck_tape_ok(tape.data(), tape.size(), count))
    fail("pluck: the tape %s is not a valid pluck tape", tape_path.c_str());
  const uint8_t* data = tape.data();

  using twill::perf_case::kPluckMaxFrames;
  using twill::perf_case::PluckSpan;
  using twill::perf_case::read_pluck_span;
  std::unique_ptr<twill::PlaitsVoice> voices[8];
  for (int i = 0; i < 8; ++i) {
    voices[i] = std::make_unique<twill::PlaitsVoice>();
    voices[i]->seed_random(0x21u + uint32_t(i) * 0x9E3779B9u);
  }
  struct State {
    unsigned long long started = ~0ull;
    unsigned long long released = 0;
    long long gate = 0;
    int quiet = 0;
    bool retired = false;
  } states[8];

  std::vector<float> samples(size_t(kPluckMaxFrames) * 2);
  size_t out_pos = 0;
  uint64_t grids = 0;
  uint64_t section_frames[3] = {};
  uint32_t last_section = 0;
  bool seen_size7 = false, seen_size8 = false, seen_size9 = false;
  bool seen_retrigger = false, seen_release = false, seen_pan = false;
  bool pan_seen[3][8] = {};
  float last_gl[3][8] = {}, last_gr[3][8] = {};
  for (uint32_t si = 0; si < count; ++si) {
    PluckSpan e;
    read_pluck_span(data, si, e);
    if (e.job < 0 || e.job >= 8 || e.n != 12 || e.size < 0 || e.size > 100000 || e.section > 2 ||
        e.section < last_section)
      fail("pluck: bad span %u in %s", si, tape_path.c_str());
    last_section = e.section;
    twill::MacroParams p;
    p.note = e.note;
    p.harmonics = e.harmonics;
    p.timbre = e.timbre;
    p.morph = e.morph;
    p.decay = e.decay;
    p.lpg_colour = e.lpg_colour;
    p.fm_amount = e.fm_amount;
    p.timbre_amount = e.timbre_amount;
    p.morph_amount = e.morph_amount;
    p.use_lpg = e.use_lpg;
    p.engine = e.engine;
    p.arp_step = e.arp_step;
    p.level = e.level;
    p.envelope = e.envelope;
    twill::PlaitsVoice& v = *voices[e.job];
    State& st = states[e.job];
    bool retrigger = false;
    if (e.started != st.started) {
      if (st.started != ~0ull) retrigger = true;
      if (st.retired) {
        v.silence_strings();
        v.seed_random(uint32_t(e.started));
      }
      v.note_on();
      st.started = e.started;
      st.released = e.started;
      st.retired = false;
    }
    if (e.section == 1) st.retired = false;
    st.gate = e.gate;
    st.quiet = e.quiet;
    if (st.retired) continue;
    bool span_rendered = false;
    twill::PluckSpanBatch batch;
    float main[12];
    batch.render_span(v, p, e.engine, st, 0, e.size, e.n, e.clock, main,
                      [&](int, uint64_t grid_clock, const twill::PluckGridBatch::Input&, const float* mono) {
      if (out_pos + 12 > kPluckMaxFrames) fail("pluck: the tape exceeds the output bound");
      span_rendered = true;
      float peak = 0;
      for (int i = 0; i < 12; ++i) {
        samples[2 * (out_pos + i)] = mono[i] * e.gl;
        samples[2 * (out_pos + i) + 1] = mono[i] * e.gr;
        peak = std::max(peak, std::fabs(mono[i]));
      }
      out_pos += 12;
      section_frames[e.section] += 12;
      ++grids;
      if (st.gate > 0) {
        st.gate -= e.n;
        if (st.gate <= 0) {
          seen_release = true;
          st.released = grid_clock;
          v.note_off();
        }
      } else {
        st.quiet = peak < twill::kQuietLevel ? st.quiet + 1 : 0;
        if (st.quiet > twill::kQuietBlocksToFree || grid_clock - st.released > twill::kMaxRingSamples)
          st.retired = true;
      }
      return !st.retired;
    });
    if (!span_rendered) continue;
    if (e.size == 7) seen_size7 = true;
    if (e.size == 8) seen_size8 = true;
    if (e.size == 9) seen_size9 = true;
    if (retrigger) seen_retrigger = true;
    if (e.section == 2) {
      if (pan_seen[2][e.job] && (last_gl[2][e.job] != e.gl || last_gr[2][e.job] != e.gr)) seen_pan = true;
      pan_seen[2][e.job] = true;
      last_gl[2][e.job] = e.gl;
      last_gr[2][e.job] = e.gr;
    }
  }
  if (!seen_size7 || !seen_size8 || !seen_size9 || !seen_retrigger || !seen_release || !seen_pan)
    fail("pluck: the fixture does not exercise 7-, 8- and 9-grid spans, retriggers, releases and changing pan");
  samples.resize(out_pos * 2);
  if (section_frames[0] + section_frames[1] + section_frames[2] != out_pos)
    fail("pluck: the output frames do not add up");
  const uint64_t basis = 1469598103934665603ull;
  const uint64_t main_hash = fnv1a(basis, samples.data(), size_t(section_frames[0]) * 2 * sizeof(float));
  const uint64_t cont_hash = fnv1a(basis, samples.data() + size_t(section_frames[0]) * 2,
                                   size_t(section_frames[1]) * 2 * sizeof(float));
  const uint64_t edge_hash = fnv1a(basis, samples.data() + size_t(section_frames[0] + section_frames[1]) * 2,
                                   size_t(section_frames[2]) * 2 * sizeof(float));
  std::string expected_text = "twill-perf/pluck/1\n";
  expected_text += "spans=" + std::to_string(count) + "\n";
  expected_text += "grids=" + std::to_string(grids) + "\n";
  expected_text += "main_frames=" + std::to_string(section_frames[0]) + "\n";
  expected_text += "main_digest=fnv1a64:" + hex64(main_hash) + "\n";
  expected_text += "continuation_frames=" + std::to_string(section_frames[1]) + "\n";
  expected_text += "continuation_digest=fnv1a64:" + hex64(cont_hash) + "\n";
  expected_text += "edge_frames=" + std::to_string(section_frames[2]) + "\n";
  expected_text += "edge_digest=fnv1a64:" + hex64(edge_hash) + "\n";
  bool expected_ok = false;
  const std::string expected = read_text(expected_path, expected_ok);
  if (!expected_ok) fail("pluck: the expected output %s is missing or unreadable", expected_path.c_str());
  if (inject.empty() && expected_text != expected) fail("pluck: the output does not match the expected output");

  std::string guest_output;
  std::string guest_digest;
  const uint64_t instructions = run_guest(guest_path, guest_digest, &guest_output, true);
  const std::string pluck_error = pluck_token(guest_output, "pluck_error");
  if (!pluck_error.empty()) fail("pluck: the guest reported pluck_error=%s", pluck_error.c_str());
  if (guest_digest.empty()) fail("pluck: the guest printed no digest: %s", guest_output.c_str());
  if (pluck_token(guest_output, "pluck_resume_ok") != "1" || pluck_token(guest_output, "pluck_account_ok") != "1")
    fail("pluck: the guest self-check failed: %s", guest_output.c_str());
  run_engine_guest(guest_path);
  const std::string guest_cont = pluck_token(guest_output, "guest_continuation");
  const std::string guest_edge = pluck_token(guest_output, "guest_edge");
  if (guest_digest != hex64(main_hash))
    fail("pluck: the guest main digest %s does not match the host digest %s", guest_digest.c_str(),
         hex64(main_hash).c_str());
  if (guest_cont != hex64(cont_hash))
    fail("pluck: the guest continuation digest %s does not match the host digest %s", guest_cont.c_str(),
         hex64(cont_hash).c_str());
  if (guest_edge != hex64(edge_hash))
    fail("pluck: the guest edge digest %s does not match the host digest %s", guest_edge.c_str(),
         hex64(edge_hash).c_str());

  bool ok = true;
  const uint64_t guest_grouped = pluck_counter(guest_output, "pluck_grouped_grids", ok);
  const uint64_t guest_scalar = pluck_counter(guest_output, "pluck_scalar_grids", ok);
  const uint64_t guest_grids = pluck_counter(guest_output, "pluck_grids", ok);
  const uint64_t guest_attempts = pluck_counter(guest_output, "pluck_group_attempts", ok);
  const uint64_t guest_main_frames = pluck_counter(guest_output, "pluck_main_frames", ok);
  const uint64_t guest_cont_frames = pluck_counter(guest_output, "pluck_continuation_frames", ok);
  const uint64_t guest_edge_frames = pluck_counter(guest_output, "pluck_edge_frames", ok);
  const char* const reason_keys[] = {
      "pluck_fallback_warmup",       "pluck_fallback_gate",       "pluck_fallback_quiet",
      "pluck_fallback_ring",         "pluck_fallback_tail",       "pluck_fallback_retry",
      "pluck_fallback_unsupported",  "pluck_fallback_trigger",    "pluck_fallback_noise",
      "pluck_fallback_unprepared",   "pluck_fallback_params",     "pluck_fallback_ratio",
      "pluck_fallback_noise_amount", "pluck_fallback_moving",     "pluck_fallback_short",
  };
  uint64_t reasons[15] = {};
  for (int i = 0; i < 15; ++i) reasons[i] = pluck_counter(guest_output, reason_keys[i], ok);
  if (!ok) fail("pluck: the guest output is missing counters: %s", guest_output.c_str());
  uint64_t reason_sum = 0;
  for (uint64_t value : reasons) reason_sum += value;
  if (guest_grouped + guest_scalar != guest_grids)
    fail("pluck: grouped %llu plus scalar %llu does not account for every grid %llu",
         static_cast<unsigned long long>(guest_grouped), static_cast<unsigned long long>(guest_scalar),
         static_cast<unsigned long long>(guest_grids));
  if (inject == "missing-grid") --grids;
  if (guest_grids != grids) fail("pluck: the guest rendered %llu grids, the host rendered %llu",
                                 static_cast<unsigned long long>(guest_grids),
                                 static_cast<unsigned long long>(grids));
  if (reason_sum != guest_scalar)
    fail("pluck: the fallback reasons total %llu, scalar grids are %llu",
         static_cast<unsigned long long>(reason_sum), static_cast<unsigned long long>(guest_scalar));
  if (guest_main_frames != section_frames[0] || guest_cont_frames != section_frames[1] ||
      guest_edge_frames != section_frames[2])
    fail("pluck: the guest frame counts do not match the host");

  if (inject == "altered-sample") {
    uint32_t bits;
    std::memcpy(&bits, &samples[37], sizeof bits);
    bits ^= 1u;
    std::memcpy(&samples[37], &bits, sizeof bits);
  }

  Output output(output_path);
  output.text(expected_text);
  output.write(samples.data(), samples.size() * sizeof(float));
  output.close();

  uint64_t reported_instructions = instructions;
  if (inject == "over-budget-instructions") reported_instructions = 753678115;
  if (inject == "post-merge-at-limit") reported_instructions = 435182965;
  if (inject == "post-merge-over-limit") reported_instructions = 435182966;
  uint64_t reported_scalar = guest_scalar;
  if (inject == "over-limit-scalar-grids") reported_scalar = 34005;
  if (inject == "over-strict-scalar-grids") reported_scalar = 641;
  std::vector<Count> counts;
  std::vector<Unit> units;
  auto add = [&](const char* name, uint64_t value, const char* unit) {
    counts.push_back(Count{name, value});
    units.push_back(Unit{name, unit});
  };
  add("guest_instructions", reported_instructions, "guest_arm_instruction");
  add("pluck_grouped_grids", guest_grouped, "grid");
  add("pluck_scalar_grids", reported_scalar, "grid");
  add("pluck_grids", guest_grids, "grid");
  add("pluck_group_attempts", guest_attempts, "group_attempt");
  for (int i = 0; i < 15; ++i) add(reason_keys[i], reasons[i], "grid");
  add("pluck_fallback_sum", reason_sum, "grid");
  add("pluck_main_frames", guest_main_frames, "frame");
  add("pluck_continuation_frames", guest_cont_frames, "frame");
  add("pluck_edge_frames", guest_edge_frames, "frame");
  print_measurement("pluck", units, counts, {}, output.bytes);
}


void run_pad(const std::string& output_path, const std::string& guest_path) {
  Output output(output_path);
  std::vector<Count> counts;
  std::vector<Unit> units;
  uint64_t total = 0;
  for (const char* name : {"held", "sweep", "chord"}) {
    const auto path = guest_path + "/" + name + ".txt";
    if (!read_manifest(path).stop) infra("pad: missing measurement boundary for %s", name);
    std::string digest, detail;
    const auto count = run_guest(path, digest, &detail, true);
    if (!count || digest.empty()) fail("pad: %s comparison failed: %s", name, detail.c_str());
    counts.push_back({name, count});
    units.push_back({name, "guest_arm_instruction"});
    output.text(std::string(name) + "=" + digest + "\n");
    total += count;
  }
  output.close();
  counts.push_back({"total", total});
  units.push_back({"total", "guest_arm_instruction"});
  print_measurement("pad", units, counts, {}, output.bytes);
}

void run_chords(const std::string& output_path, const std::string& guest_path, const std::string& expected_path,
                const std::string& inject) {
  if (!inject.empty() && inject != "altered-sample") fail("chords: unknown injection %s", inject.c_str());
  std::string text;
  std::vector<Count> counts;
  std::vector<Unit> units;
  uint64_t total = 0;
  for (const char* name : {"held", "changing", "held_auto", "changing_auto"}) {
    const auto path = guest_path + "/" + name + ".txt";
    if (!read_manifest(path).stop) infra("chords: missing measurement boundary for %s", name);
    std::string digest, detail;
    const auto count = run_guest(path, digest, &detail, true);
    if (!count || digest.empty()) fail("chords: %s comparison failed: %s", name, detail.c_str());
    if (inject == "altered-sample" && std::string(name) == "held") digest[0] = digest[0] == '0' ? '1' : '0';
    counts.push_back({name, count});
    units.push_back({name, "guest_arm_instruction"});
    text += std::string(name) + "=" + digest + "\n";
    total += count;
  }
  bool expected_ok = false;
  const std::string expected = read_text(expected_path, expected_ok);
  if (!expected_ok) fail("chords: the expected output %s is missing or unreadable", expected_path.c_str());
  if (inject.empty() && text != expected) fail("chords: the output does not match the expected output");
  Output output(output_path);
  output.text(text);
  output.close();
  counts.push_back({"total", total});
  units.push_back({"total", "guest_arm_instruction"});
  print_measurement("chords", units, counts, {}, output.bytes);
}

void run_sampler_mix(const std::string& output_path, const std::string& guest_path, const std::string& expected_path,
                     const std::string& inject) {
  if (!inject.empty() && inject != "altered-sample" && inject != "overread")
    fail("sampler-mix: unknown injection %s", inject.c_str());
  std::string text;
  std::vector<Count> counts;
  uint64_t interpolation = 0, mixing = 0, guard_reads = 0;
  for (const std::string source : {"mono", "stereo"}) {
    std::string digest, mixing_digest;
    const uint64_t source_interpolation = run_guest(guest_path + "/" + source + "_interpolation.txt", digest);
    const uint64_t source_mixing = run_guest(guest_path + "/" + source + "_mixing.txt", mixing_digest);
    if (digest != mixing_digest) fail("sampler-mix: the %s runs disagree", source.c_str());
    if (inject == "altered-sample" && source == "mono") digest[0] = digest[0] == '0' ? '1' : '0';
    text += source + "=" + digest + "\n";
    interpolation += source_interpolation;
    mixing += source_mixing;
    counts.push_back({source + "_interpolation", source_interpolation});
    counts.push_back({source + "_mixing", source_mixing});
    counts.push_back({source, source_interpolation + source_mixing});
  }
  std::string edges;
  run_guest(guest_path + (inject == "overread" ? "/overread.txt" : "/edges.txt"), edges, nullptr, false, &guard_reads);
  text += "edges=" + edges + "\n";
  counts.push_back({"interpolation", interpolation});
  counts.push_back({"mixing", mixing});
  counts.push_back({"total", interpolation + mixing});
  counts.push_back({"edge_guard_reads", guard_reads});

  bool expected_ok = false;
  const std::string expected = read_text(expected_path, expected_ok);
  if (!expected_ok) fail("sampler-mix: the expected output %s is missing or unreadable", expected_path.c_str());
  if (inject.empty() && text != expected)
    fail("sampler-mix: expected %s, actual %s", expected.c_str(), text.c_str());
  Output output(output_path);
  output.text(text);
  output.close();
  std::vector<Unit> units;
  for (const Count& count : counts)
    units.push_back({count.name, std::string(count.name) == "edge_guard_reads" ? "guest_memory_read"
                                                                               : "guest_arm_instruction"});
  print_measurement("sampler-mix", units, counts, {}, output.bytes);
}

void run_chords_demo(const std::string& output_path, const std::string& expected_path, const std::string& inject) {
  if (!inject.empty() && inject != "altered-sample") fail("chords-demo: unknown injection %s", inject.c_str());
  DispatchPlatform platform;
  twill::App app(platform);
  if (!app.start()) fail("chords-demo: the demo app did not start");
  twill::Engine& engine = app.engine();
  engine.start_workers(0, nullptr, nullptr, true);
  const twill::Project project = app.project();
  const double ticks_per_bar = double(project.bar_ticks());
  const int loop_frames = int(double(8) * ticks_per_bar * 60.0 * double(twill::Engine::kSampleRate) /
                                 (double(project.tempo) * double(twill::kTicksPerQuarter)) +
                             0.5);
  constexpr int kFollowingFrames = 1024;
  if (loop_frames <= 0) fail("chords-demo: the demo song length is invalid");
  const int frames = loop_frames + kFollowingFrames;
  engine.locate(0);
  engine.play();
  std::vector<float> audio(size_t(frames) * 2);
  const int block = 1024;
  for (int pos = 0; pos < frames; pos += block) {
    const int n = std::min(block, frames - pos);
    engine.render(&audio[size_t(pos) * 2], n);
  }
  app.stop();
  const uint64_t digest = fnv1a(1469598103934665603ull, audio.data(), audio.size() * sizeof(float));
  std::string header = "twill-perf/chords-demo/1\n";
  header += "frames=" + std::to_string(frames) + "\n";
  header += "loop_frames=" + std::to_string(loop_frames) + "\n";
  header += "following_frames=" + std::to_string(kFollowingFrames) + "\n";
  header += "channels=2\n";
  header += "sample_rate=" + std::to_string(twill::Engine::kSampleRate) + "\n";
  header += "digest=fnv1a64:" + hex64(digest) + "\n";
  bool expected_ok = false;
  const std::string expected = read_text(expected_path, expected_ok);
  if (!expected_ok) fail("chords-demo: the expected output %s is missing or unreadable", expected_path.c_str());
  if (inject.empty() && header != expected) fail("chords-demo: the Demo output does not match the expected output");
  if (inject == "altered-sample") {
    uint32_t bits;
    std::memcpy(&bits, &audio[101], sizeof bits);
    bits ^= 1u;
    std::memcpy(&audio[101], &bits, sizeof bits);
  }
  Output output(output_path);
  output.text(header);
  output.write(audio.data(), audio.size() * sizeof(float));
  output.close();
  const std::vector<Count> counts = {
      {"audio_frames", uint64_t(frames)},
      {"loop_frames", uint64_t(loop_frames)},
      {"following_frames", uint64_t(kFollowingFrames)},
  };
  const std::vector<Unit> units = {
      {"audio_frames", "frame"},
      {"loop_frames", "frame"},
      {"following_frames", "frame"},
  };
  print_measurement("chords-demo", units, counts, {}, output.bytes);
}

void run_pluck_master(const std::string& output_path, const std::string& expected_path, const std::string& inject) {
  if (!inject.empty() && inject != "altered-sample") fail("pluck-master: unknown injection %s", inject.c_str());
  DispatchPlatform platform;
  twill::App app(platform);
  if (!app.start()) fail("pluck-master: the demo app did not start");
  twill::Engine& engine = app.engine();
  engine.start_workers(0, nullptr, nullptr, true);
  const twill::Project project = app.project();
  const double ticks_per_bar = double(project.bar_ticks());
  const int frames = int(double(8) * ticks_per_bar * 60.0 * double(twill::Engine::kSampleRate) /
                             (double(project.tempo) * double(twill::kTicksPerQuarter)) +
                         0.5);
  if (frames <= 0) fail("pluck-master: the demo song length is invalid");
  engine.locate(0);
  engine.play();
  std::vector<float> audio(size_t(frames) * 2);
  const int block = 1024;
  for (int pos = 0; pos < frames; pos += block) {
    const int n = std::min(block, frames - pos);
    engine.render(&audio[size_t(pos) * 2], n);
  }
  app.stop();
  const uint64_t digest = fnv1a(1469598103934665603ull, audio.data(), audio.size() * sizeof(float));
  std::string header = "twill-perf/pluck-master/1\n";
  header += "frames=" + std::to_string(frames) + "\n";
  header += "channels=2\n";
  header += "sample_rate=" + std::to_string(twill::Engine::kSampleRate) + "\n";
  header += "digest=fnv1a64:" + hex64(digest) + "\n";
  bool expected_ok = false;
  const std::string expected = read_text(expected_path, expected_ok);
  if (!expected_ok) fail("pluck-master: the expected output %s is missing or unreadable", expected_path.c_str());
  if (inject.empty() && header != expected) fail("pluck-master: the master output does not match the expected output");
  if (inject == "altered-sample") {
    uint32_t bits;
    std::memcpy(&bits, &audio[101], sizeof bits);
    bits ^= 1u;
    std::memcpy(&audio[101], &bits, sizeof bits);
  }
  Output output(output_path);
  output.text(header);
  output.write(audio.data(), audio.size() * sizeof(float));
  output.close();
  const std::vector<Count> counts = {
      {"audio_frames", uint64_t(frames)},
  };
  const std::vector<Unit> units = {
      {"audio_frames", "frame"},
  };
  print_measurement("pluck-master", units, counts, {}, output.bytes);
}

void run_pluck_song(const std::string& output_path, const std::string& project_path,
                    const std::string& expected_path, const std::string& inject) {
  if (!inject.empty() && inject != "altered-sample") fail("pluck-song: unknown injection %s", inject.c_str());
  std::vector<uint8_t> fixture;
  if (!read_file(project_path, fixture)) fail("pluck-song: the fixture %s is missing or unreadable", project_path.c_str());
  twill::Project project;
  std::string error;
  if (!twill::load_project(fixture.data(), fixture.size(), project, error))
    fail("pluck-song: the fixture %s did not load: %s", project_path.c_str(), error.c_str());
  if (project.tracks.size() != 6) fail("pluck-song: expected six tracks, found %zu", project.tracks.size());
  for (size_t i = 0; i < project.tracks.size(); ++i) {
    const twill::Track& track = project.tracks[i];
    if (track.instrument != twill::InstrumentType::Macro || track.macro.engine != 19)
      fail("pluck-song: track %zu does not use the Pluck model", i);
    if (track.mute || track.solo) fail("pluck-song: track %zu is disabled", i);
    if (track.arrangement.empty()) fail("pluck-song: track %zu has no arrangement", i);
  }
  struct Observer : twill::Engine::Observer {
    uint64_t events = 0;
    uint64_t other = 0;
    uint64_t tracks[twill::kMaxTracks] = {};
    void note_on(int track, uint8_t, uint64_t, const twill::MacroParams& params) override {
      ++events;
      if (track >= 0 && track < twill::kMaxTracks) ++tracks[track];
      if (params.engine != 19) ++other;
    }
  } observer;
  constexpr int kFrames = 921600;
  constexpr int kBlock = 1024;
  twill::Engine engine(64);
  engine.set_observer(&observer);
  engine.start_workers(0, nullptr, nullptr, true);
  engine.submit(twill::build_snapshot(project, twill::kMaxTracks, 1));
  engine.locate(0);
  engine.play();
  std::vector<float> audio(size_t(kFrames) * 2);
  for (int pos = 0; pos < kFrames; pos += kBlock)
    engine.render(&audio[size_t(pos) * 2], kBlock);
  engine.set_observer(nullptr);
  int nonzero = 0;
  for (size_t i = 0; i < project.tracks.size(); ++i) {
    if (observer.tracks[i] == 0) fail("pluck-song: track %zu started no notes", i);
    if (engine.take_track_peak(int(i)) <= 0.0f) fail("pluck-song: track %zu produced no audio", i);
    ++nonzero;
  }
  if (observer.other != 0) fail("pluck-song: %llu non-Pluck notes rendered",
                                static_cast<unsigned long long>(observer.other));
  const uint64_t digest = fnv1a(1469598103934665603ull, audio.data(), audio.size() * sizeof(float));
  std::string header = "twill-perf/pluck-song/1\n";
  header += "frames=" + std::to_string(kFrames) + "\n";
  header += "channels=2\n";
  header += "sample_rate=" + std::to_string(twill::Engine::kSampleRate) + "\n";
  header += "tracks=" + std::to_string(project.tracks.size()) + "\n";
  header += "nonzero_tracks=" + std::to_string(nonzero) + "\n";
  header += "note_events=" + std::to_string(observer.events) + "\n";
  header += "other_engine_events=" + std::to_string(observer.other) + "\n";
  header += "digest=fnv1a64:" + hex64(digest) + "\n";
  bool expected_ok = false;
  const std::string expected = read_text(expected_path, expected_ok);
  if (!expected_ok) fail("pluck-song: the expected output %s is missing or unreadable", expected_path.c_str());
  if (inject.empty() && header != expected) fail("pluck-song: the master output does not match the expected output");
  if (inject == "altered-sample") {
    uint32_t bits;
    std::memcpy(&bits, &audio[101], sizeof bits);
    bits ^= 1u;
    std::memcpy(&audio[101], &bits, sizeof bits);
  }
  Output output(output_path);
  output.text(header);
  output.write(audio.data(), audio.size() * sizeof(float));
  output.close();
  const std::vector<Count> counts = {
      {"audio_frames", uint64_t(kFrames)},
      {"tracks", uint64_t(project.tracks.size())},
      {"nonzero_tracks", uint64_t(nonzero)},
      {"note_events", observer.events},
      {"other_engine_events", observer.other},
  };
  const std::vector<Unit> units = {
      {"audio_frames", "frame"},
      {"tracks", "track"},
      {"nonzero_tracks", "track"},
      {"note_events", "note"},
      {"other_engine_events", "note"},
  };
  print_measurement("pluck-song", units, counts, {}, output.bytes);
}

struct EquivGuestFixture {
  int kind = 0;
  std::string name;
  uint64_t frames = 0, main_frames = 0, continuation_frames = 0, channel_samples = 0;
  uint64_t spans_frames[3] = {};
  uint64_t spans_grids[3] = {};
  uint64_t pluck_grouped = 0;
  uint64_t pad_frames = 0;
  uint64_t wavetable_voice_blocks = 0;
  uint64_t sampler_frames = 0;
  uint64_t pan_frames = 0;
  uint64_t scale_frames = 0;
  uint64_t scalar_tail_frames = 0;
  uint64_t digest = 0;
  std::vector<uint32_t> bits;
};

bool equiv_token(const std::vector<std::string>& tokens, const char* key, std::string& out) {
  const std::string prefix = std::string(key) + "=";
  for (const std::string& token : tokens) {
    if (token.size() >= prefix.size() && token.compare(0, prefix.size(), prefix) == 0) {
      out = token.substr(prefix.size());
      return true;
    }
  }
  return false;
}

bool equiv_u64_token(const std::vector<std::string>& tokens, const char* key, uint64_t& out) {
  std::string text;
  if (!equiv_token(tokens, key, text) || text.empty()) return false;
  errno = 0;
  char* end = nullptr;
  const unsigned long long value = std::strtoull(text.c_str(), &end, 10);
  if (errno != 0 || end != text.c_str() + text.size()) return false;
  out = uint64_t(value);
  return true;
}

bool parse_equiv_hex(const std::string& text, uint32_t& out) {
  if (text.size() != 8) return false;
  uint32_t value = 0;
  for (char c : text) {
    uint32_t digit;
    if (c >= '0' && c <= '9') digit = uint32_t(c - '0');
    else if (c >= 'a' && c <= 'f') digit = uint32_t(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F') digit = uint32_t(c - 'A' + 10);
    else return false;
    value = (value << 4) | digit;
  }
  out = value;
  return true;
}

bool parse_equiv_hex64(const std::string& text, uint64_t& out) {
  uint32_t high = 0, low = 0;
  if (text.size() != 16 || !parse_equiv_hex(text.substr(0, 8), high) ||
      !parse_equiv_hex(text.substr(8, 8), low))
    return false;
  out = (uint64_t(high) << 32) | uint64_t(low);
  return true;
}

bool parse_equiv_guest(const std::string& text, std::vector<EquivGuestFixture>& out, uint32_t expected_count,
                       std::string& error) {
  const std::vector<std::string> lines = split_lines(text);
  out.clear();
  for (size_t line_index = 0; line_index < lines.size(); ++line_index) {
    const std::string& line = lines[line_index];
    const size_t error_at = line.find("equiv_error=");
    if (error_at != std::string::npos) {
      error = line.substr(error_at);
      return false;
    }
    if (line.rfind("EQUIV_FIXTURE ", 0) != 0) continue;
    const std::vector<std::string> tokens = words(line.substr(14));
    EquivGuestFixture f;
    uint64_t index = 0, kind = 0;
    std::string name, digest;
    if (!equiv_u64_token(tokens, "index", index) || !equiv_u64_token(tokens, "kind", kind) ||
        !equiv_token(tokens, "name", name) || !equiv_token(tokens, "digest", digest) ||
        digest.rfind("fnv1a64:", 0) != 0 || digest.size() != 8 + 16 ||
        !parse_equiv_hex64(digest.substr(8), f.digest)) {
      error = "malformed fixture summary: " + line;
      return false;
    }
    f.kind = int(kind);
    f.name = name;
    bool ok = index == out.size() && equiv_u64_token(tokens, "frames", f.frames) &&
              equiv_u64_token(tokens, "main_frames", f.main_frames) &&
              equiv_u64_token(tokens, "continuation_frames", f.continuation_frames) &&
              equiv_u64_token(tokens, "channel_samples", f.channel_samples) &&
              equiv_u64_token(tokens, "pluck_grouped", f.pluck_grouped) &&
              equiv_u64_token(tokens, "pad_frames", f.pad_frames) &&
              equiv_u64_token(tokens, "wavetable_voice_blocks", f.wavetable_voice_blocks) &&
              equiv_u64_token(tokens, "sampler_frames", f.sampler_frames) &&
              equiv_u64_token(tokens, "pan_frames", f.pan_frames) &&
              equiv_u64_token(tokens, "scale_frames", f.scale_frames) &&
              equiv_u64_token(tokens, "scalar_tail_frames", f.scalar_tail_frames);
    for (int i = 0; i < 3; ++i) {
      char frame_key[32], grid_key[32];
      std::snprintf(frame_key, sizeof frame_key, "spans_frames_%d", i + 3);
      std::snprintf(grid_key, sizeof grid_key, "spans_grids_%d", i + 3);
      ok = ok && equiv_u64_token(tokens, frame_key, f.spans_frames[i]) &&
           equiv_u64_token(tokens, grid_key, f.spans_grids[i]);
    }
    if (!ok || line_index + 1 >= lines.size() || lines[line_index + 1].rfind("EQUIV_SAMPLES ", 0) != 0) {
      error = "malformed or incomplete fixture record: " + line;
      return false;
    }
    const std::string& sample_line = lines[line_index + 1];
    const size_t hex_start = std::string("EQUIV_SAMPLES ").size();
    const std::string hex = sample_line.substr(hex_start);
    if (hex.size() !=
        size_t(twill::perf_case::kAudioEquivMainFrames + twill::perf_case::kAudioEquivContinuationFrames) * 2 * 8) {
      error = "wrong sample count in fixture " + name;
      return false;
    }
    f.bits.resize(hex.size() / 8);
    for (size_t i = 0; i < f.bits.size(); ++i)
      if (!parse_equiv_hex(hex.substr(i * 8, 8), f.bits[i])) {
        error = "malformed sample data in fixture " + name;
        return false;
      }
    out.push_back(std::move(f));
    ++line_index;
  }
  if (out.size() != expected_count) {
    error = "expected " + std::to_string(expected_count) + " fixtures, found " + std::to_string(out.size());
    return false;
  }
  return true;
}

uint64_t equiv_hash_bits(const std::vector<uint32_t>& bits) {
  uint64_t hash = 1469598103934665603ull;
  for (uint32_t word : bits) {
    for (int i = 0; i < 4; ++i) {
      hash ^= uint8_t((word >> (8 * i)) & 0xffu);
      hash *= 1099511628211ull;
    }
  }
  return hash;
}

std::string run_guest(const char* case_name, const std::string& elf_path, std::vector<std::string> owned) {
  if (access(elf_path.c_str(), R_OK) != 0)
    infra("%s: the guest %s is missing or unreadable", case_name, elf_path.c_str());
  const std::string stdout_path = elf_path + ".guest-out";
  const std::string stderr_path = elf_path + ".guest-err";
  std::remove(stdout_path.c_str());
  std::remove(stderr_path.c_str());
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, stdout_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, stderr_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
  std::vector<char*> argv;
  for (std::string& arg : owned) argv.push_back(const_cast<char*>(arg.c_str()));
  argv.push_back(nullptr);
  pid_t pid = 0;
  const int spawned = posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&actions);
  if (spawned != 0) infra("%s: cannot run %s: %s", case_name, argv[0], std::strerror(spawned));
  int status = 0;
  if (waitpid(pid, &status, 0) < 0) infra("%s: waitpid failed: %s", case_name, std::strerror(errno));
  bool out_ok = false, err_ok = false;
  const std::string guest_out = read_text(stdout_path, out_ok);
  const std::string guest_err = read_text(stderr_path, err_ok);
  std::remove(stdout_path.c_str());
  std::remove(stderr_path.c_str());
  if (!out_ok && !err_ok) infra("%s: cannot read the guest output", case_name);
  const std::string combined = guest_err + "\n" + guest_out;
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
    fail("%s: the guest failed: %s", case_name, combined.c_str());
  return combined;
}

std::string run_equiv_guest(const std::string& elf_path) {
  return run_guest("audio-equivalence", elf_path,
                   {"qemu-system-arm", "-M", "virt", "-cpu", "cortex-a15", "-smp", "1", "-nodefaults", "-nographic",
                    "-monitor", "none", "-semihosting-config", "enable=on,target=native", "-kernel", elf_path});
}

float equiv_sample(uint32_t bits) {
  float value;
  std::memcpy(&value, &bits, sizeof value);
  return value;
}

float equiv_bound(uint32_t kind) {
  constexpr float kLargestDifference = 2e-4f;
  return kind == twill::perf_case::kAudioEquivSamplerLoop || kind == twill::perf_case::kAudioEquivPanRamp
             ? 0
             : kLargestDifference;
}

struct EquivComparison {
  std::vector<EquivGuestFixture> scalar_fixtures, vector_fixtures;
  uint64_t outside_bound = 0, compared = 0;
};

EquivComparison compare_equiv_guests(const std::string& guest_path, int rate,
                                     const std::vector<twill::perf_case::AudioEquivFixture>& fixtures,
                                     const std::string& inject) {
  const uint32_t fixture_count = uint32_t(fixtures.size());
  const std::string elf = "/audio_equiv_" + std::to_string(rate) + ".elf";
  const std::string scalar_elf = guest_path + "/scalar" + elf;
  const std::string vector_elf = guest_path + "/vector" + elf;
  const std::string scalar_text = run_equiv_guest(scalar_elf);
  const std::string vector_text = run_equiv_guest(inject == "vector-disabled" ? scalar_elf : vector_elf);
  EquivComparison result;
  auto& [scalar_fixtures, vector_fixtures, outside_bound, compared] = result;
  const std::string at_rate = rate == 48000 ? "" : " rate=" + std::to_string(rate);
  std::string error;
  if (!parse_equiv_guest(scalar_text, scalar_fixtures, fixture_count, error))
    fail("audio-equivalence: scalar guest output: %s", error.c_str());
  if (!parse_equiv_guest(vector_text, vector_fixtures, fixture_count, error))
    fail("audio-equivalence: vector guest output: %s", error.c_str());

  for (uint32_t i = 0; i < fixture_count; ++i) {
    const EquivGuestFixture& s = scalar_fixtures[i];
    const EquivGuestFixture& v = vector_fixtures[i];
    const char* expected_name = twill::perf_case::audio_equiv_fixture_name(fixtures[i].kind);
    if (s.kind != fixtures[i].kind || v.kind != fixtures[i].kind || s.name != expected_name ||
        v.name != expected_name) {
      error = "fixture " + std::to_string(i) + " does not match the tape";
      break;
    }
    if (s.frames != uint64_t(twill::perf_case::kAudioEquivMainFrames +
                             twill::perf_case::kAudioEquivContinuationFrames) ||
        s.main_frames != uint64_t(twill::perf_case::kAudioEquivMainFrames) ||
        s.continuation_frames != uint64_t(twill::perf_case::kAudioEquivContinuationFrames) ||
        s.channel_samples != uint64_t(twill::perf_case::kAudioEquivMainFrames +
                                      twill::perf_case::kAudioEquivContinuationFrames) * 2 ||
        v.frames != s.frames || v.main_frames != s.main_frames ||
        v.continuation_frames != s.continuation_frames || v.channel_samples != s.channel_samples ||
        s.bits.size() != s.channel_samples || v.bits.size() != v.channel_samples) {
      error = "fixture " + std::string(expected_name) + " has wrong frame or channel counts";
      break;
    }
    if (equiv_hash_bits(s.bits) != s.digest) {
      error = "scalar digest mismatch for fixture " + std::string(expected_name);
      break;
    }
    if (equiv_hash_bits(v.bits) != v.digest) {
      error = "vector digest mismatch for fixture " + std::string(expected_name);
      break;
    }
  }
  if (!error.empty()) fail("audio-equivalence: %s", error.c_str());

  if (inject == "flip-first" || inject == "flip-boundary" || inject == "flip-final") {
    int frame = inject == "flip-first" ? 0 : inject == "flip-boundary" ? twill::perf_case::kAudioEquivMainFrames
                                                                       : twill::perf_case::kAudioEquivMainFrames +
                                                                             twill::perf_case::kAudioEquivContinuationFrames - 1;
    int channel = inject == "flip-boundary" ? 1 : 0;
    const size_t sample = size_t(2 * frame + channel);
    const auto exact = std::find_if(vector_fixtures.begin(), vector_fixtures.end(),
                                    [](const EquivGuestFixture& f) { return equiv_bound(f.kind) == 0; });
    if (exact == vector_fixtures.end() || sample >= exact->bits.size())
      fail("audio-equivalence: bad flip position");
    exact->bits[sample] ^= 1u;
  }
  if (inject == "altered-pluck") {
    const float altered = equiv_sample(vector_fixtures[0].bits[0]) + 0.001f;
    std::memcpy(&vector_fixtures[0].bits[0], &altered, sizeof altered);
  }

  int first_fixture = -1, first_frame = -1, first_channel = -1;
  uint32_t first_scalar = 0, first_vector = 0;
  for (uint32_t fi = 0; fi < fixture_count; ++fi) {
    const EquivGuestFixture& s = scalar_fixtures[fi];
    const EquivGuestFixture& v = vector_fixtures[fi];
    for (size_t i = 0; i < s.bits.size(); ++i) {
      ++compared;
      const float bound = equiv_bound(fixtures[fi].kind);
      const bool matches = bound == 0
          ? s.bits[i] == v.bits[i]
          : std::fabs(equiv_sample(s.bits[i]) - equiv_sample(v.bits[i])) <= bound;
      if (!matches) {
        ++outside_bound;
        if (first_fixture < 0) {
          first_fixture = int(fi);
          first_frame = int(i / 2);
          first_channel = int(i % 2);
          first_scalar = s.bits[i];
          first_vector = v.bits[i];
        }
      }
    }
  }
  if (outside_bound)
    fail("audio-equivalence: mismatch fixture=%s frame=%d channel=%d scalar=0x%08x vector=0x%08x differences=%llu%s",
         vector_fixtures[size_t(first_fixture)].name.c_str(), first_frame, first_channel, first_scalar,
         first_vector, static_cast<unsigned long long>(outside_bound), at_rate.c_str());

  auto require_coverage = [&](const EquivGuestFixture& v, const char* path, uint64_t value) {
    if (value == 0)
      fail("audio-equivalence: missing coverage fixture=%s path=%s actual=0%s", v.name.c_str(), path, at_rate.c_str());
  };
  for (uint32_t i = 0; i < fixture_count; ++i) {
    const EquivGuestFixture& v = vector_fixtures[i];
    switch (fixtures[i].kind) {
      case twill::perf_case::kAudioEquivPluck:
      case twill::perf_case::kAudioEquivReleaseTail:
        require_coverage(v, "pluck_grouped", v.pluck_grouped);
        break;
      case twill::perf_case::kAudioEquivPad:
        require_coverage(v, "pad_frames", v.pad_frames);
        break;
      case twill::perf_case::kAudioEquivChords:
        require_coverage(v, "wavetable_voice_blocks", v.wavetable_voice_blocks);
        break;
      case twill::perf_case::kAudioEquivSamplerLoop:
        require_coverage(v, "sampler_frames", v.sampler_frames);
        break;
      case twill::perf_case::kAudioEquivPanRamp:
        require_coverage(v, "pan_frames", v.pan_frames);
        require_coverage(v, "scale_frames", v.scale_frames);
        break;
      default:
        fail("audio-equivalence: unknown fixture kind in tape");
    }
    require_coverage(v, "scalar_tail_frames", v.scalar_tail_frames);
    for (int span = 0; span < 3; ++span) {
      char frame_path[32], grid_path[32];
      std::snprintf(frame_path, sizeof frame_path, "spans_frames_%d", span + 3);
      std::snprintf(grid_path, sizeof grid_path, "spans_grids_%d", span + 3);
      require_coverage(v, frame_path, v.spans_frames[span]);
      require_coverage(v, grid_path, v.spans_grids[span]);
    }
  }
  return result;
}

void run_audio_equivalence(const std::string& output_path, const std::string& fixture_path,
                           const std::string& expected_path, const std::string& guest_path,
                           const std::string& inject) {
  if (!inject.empty() && inject != "flip-first" && inject != "flip-boundary" && inject != "flip-final" &&
      inject != "altered-pluck" && inject != "vector-disabled")
    fail("audio-equivalence: unknown injection %s", inject.c_str());
  std::vector<uint8_t> tape;
  if (!read_file(fixture_path, tape))
    fail("audio-equivalence: the fixture %s is missing or unreadable", fixture_path.c_str());
  uint32_t fixture_count = 0;
  if (!twill::perf_case::audio_equiv_tape_ok(tape.data(), tape.size(), fixture_count))
    fail("audio-equivalence: the fixture %s is not a valid tape", fixture_path.c_str());
  std::vector<twill::perf_case::AudioEquivFixture> fixtures(fixture_count);
  for (uint32_t i = 0; i < fixture_count; ++i)
    twill::perf_case::read_audio_equiv_fixture(tape.data(), i, fixtures[i]);
  if (guest_path.empty()) infra("audio-equivalence: no guest directory was given");
  const EquivComparison result = compare_equiv_guests(guest_path, 48000, fixtures, inject);
  const auto& [scalar_fixtures, vector_fixtures, outside_bound, compared] = result;
  for (int rate : {24000, 32000}) compare_equiv_guests(guest_path, rate, fixtures, "");

  std::vector<uint64_t> scalar_digests(fixture_count), vector_digests(fixture_count);
  for (uint32_t i = 0; i < fixture_count; ++i) {
    scalar_digests[i] = equiv_hash_bits(scalar_fixtures[i].bits);
    vector_digests[i] = equiv_hash_bits(vector_fixtures[i].bits);
  }
  std::string text = "twill-perf/audio-equivalence/1\n";
  text += "fixtures=" + std::to_string(fixture_count) + "\n";
  text += "main_frames=" + std::to_string(uint64_t(twill::perf_case::kAudioEquivMainFrames) * fixture_count) + "\n";
  text += "continuation_frames=" +
          std::to_string(uint64_t(twill::perf_case::kAudioEquivContinuationFrames) * fixture_count) + "\n";
  text += "channel_samples_per_fixture=" +
          std::to_string(uint64_t(twill::perf_case::kAudioEquivMainFrames +
                                  twill::perf_case::kAudioEquivContinuationFrames) * 2) + "\n";
  text += "compared_channel_samples=" + std::to_string(compared) + "\n";
  text += "samples_outside_bound=" + std::to_string(outside_bound) + "\n";
  for (uint32_t i = 0; i < fixture_count; ++i) {
    const EquivGuestFixture& v = vector_fixtures[i];
    text += "fixture " + v.name + " scalar=fnv1a64:" + hex64(scalar_digests[i]) +
            " vector=fnv1a64:" + hex64(vector_digests[i]);
    auto add = [&](const char* key, uint64_t value) {
      text += " ";
      text += key;
      text += "=";
      text += std::to_string(value);
    };
    add("spans_frames_3", v.spans_frames[0]);
    add("spans_frames_4", v.spans_frames[1]);
    add("spans_frames_5", v.spans_frames[2]);
    add("spans_grids_3", v.spans_grids[0]);
    add("spans_grids_4", v.spans_grids[1]);
    add("spans_grids_5", v.spans_grids[2]);
    add("pluck_grouped", v.pluck_grouped);
    add("pad_frames", v.pad_frames);
    add("wavetable_voice_blocks", v.wavetable_voice_blocks);
    add("sampler_frames", v.sampler_frames);
    add("pan_frames", v.pan_frames);
    add("scale_frames", v.scale_frames);
    add("scalar_tail_frames", v.scalar_tail_frames);
    text += "\n";
  }
  bool expected_ok = false;
  const std::string expected = read_text(expected_path, expected_ok);
  if (!expected_ok)
    fail("audio-equivalence: the expected output %s is missing or unreadable", expected_path.c_str());
  if (text != expected) fail("audio-equivalence: the output does not match the expected output");

  Output output(output_path);
  output.text(text);
  output.close();

  uint64_t total_spans[3] = {}, total_grids[3] = {};
  uint64_t pluck_grouped = 0, pad_frames = 0, wavetable_blocks = 0, sampler_frames = 0, pan_frames = 0,
           scale_frames = 0, scalar_tails = 0;
  for (const EquivGuestFixture& v : vector_fixtures) {
    for (int i = 0; i < 3; ++i) {
      total_spans[i] += v.spans_frames[i];
      total_grids[i] += v.spans_grids[i];
    }
    pluck_grouped += v.pluck_grouped;
    pad_frames += v.pad_frames;
    wavetable_blocks += v.wavetable_voice_blocks;
    sampler_frames += v.sampler_frames;
    pan_frames += v.pan_frames;
    scale_frames += v.scale_frames;
    scalar_tails += v.scalar_tail_frames;
  }
  std::vector<Count> counts;
  std::vector<Unit> units;
  auto add = [&](const char* name, uint64_t value, const char* unit) {
    counts.push_back(Count{name, value});
    units.push_back(Unit{name, unit});
  };
  add("fixtures", fixture_count, "fixture");
  add("main_frames", uint64_t(twill::perf_case::kAudioEquivMainFrames) * fixture_count, "frame");
  add("continuation_frames", uint64_t(twill::perf_case::kAudioEquivContinuationFrames) * fixture_count, "frame");
  add("channel_samples_per_fixture",
      uint64_t(twill::perf_case::kAudioEquivMainFrames + twill::perf_case::kAudioEquivContinuationFrames) * 2,
      "channel_sample");
  add("compared_channel_samples", compared, "channel_sample");
  add("samples_outside_bound", outside_bound, "channel_sample");
  add("span_frames_3", total_spans[0], "call");
  add("span_frames_4", total_spans[1], "call");
  add("span_frames_5", total_spans[2], "call");
  add("span_grids_3", total_grids[0], "call");
  add("span_grids_4", total_grids[1], "call");
  add("span_grids_5", total_grids[2], "call");
  add("pluck_grouped_grids", pluck_grouped, "grid");
  add("pad_vector_frames", pad_frames, "frame");
  add("wavetable_vector_voice_blocks", wavetable_blocks, "voice_block");
  add("sampler_vector_frames", sampler_frames, "frame");
  add("pan_vector_frames", pan_frames, "frame");
  add("scale_vector_frames", scale_frames, "frame");
  add("scalar_tail_frames", scalar_tails, "frame");
  print_measurement("audio-equivalence", units, counts, {}, output.bytes);
}

constexpr int kRealtimeCallbacks = 1024;
constexpr int kRealtimeFrames = 1024;
constexpr int kRealtimeHelpers = 2;
constexpr int kRealtimeSwapBlock = 512;
constexpr int kRealtimeBurstBlock = 256;
constexpr int kRealtimeBurstCount = 12;
constexpr int kRealtimeReleaseBlock = 400;
constexpr int kRealtimeTracks = 8;
constexpr int kRealtimeMaxVoices = 16;
constexpr int kRealtimeBurstTrack = 2;
constexpr size_t kRealtimeSlots = 3;

struct RealtimeTape {
  int callbacks = 0;
  int frames = 0;
  int helpers = 0;
  int swap_block = -1;
  int burst_block = -1;
  int burst_count = 0;
  int release_block = -1;
};

RealtimeTape read_realtime_tape(const std::string& path) {
  bool ok = false;
  const std::string text = read_text(path, ok);
  if (!ok) fail("realtime-audio: the tape %s is missing or unreadable", path.c_str());
  RealtimeTape tape;
  bool seen_callbacks = false, seen_frames = false, seen_helpers = false, seen_swap = false,
       seen_burst = false, seen_release = false;
  for (const std::string& line : split_lines(text)) {
    if (line[0] == '#') continue;
    const std::vector<std::string> parts = words(line);
    if (parts.empty()) continue;
    auto one = [&](int& value, bool& seen) {
      int parsed = 0;
      if (parts.size() != 2 || !parse_int(parts[1], parsed) || seen)
        fail("realtime-audio: bad tape line: %s", line.c_str());
      value = parsed;
      seen = true;
    };
    if (parts[0] == "callbacks") one(tape.callbacks, seen_callbacks);
    else if (parts[0] == "block_frames") one(tape.frames, seen_frames);
    else if (parts[0] == "helpers") one(tape.helpers, seen_helpers);
    else if (parts[0] == "snapshot_swap") one(tape.swap_block, seen_swap);
    else if (parts[0] == "voice_burst") {
      if (parts.size() != 3 || seen_burst || !parse_int(parts[1], tape.burst_block) ||
          !parse_int(parts[2], tape.burst_count))
        fail("realtime-audio: bad voice_burst line: %s", line.c_str());
      seen_burst = true;
    } else if (parts[0] == "voice_release") one(tape.release_block, seen_release);
    else fail("realtime-audio: unknown tape line: %s", line.c_str());
  }
  if (!seen_callbacks || !seen_frames || !seen_helpers || !seen_swap || !seen_burst || !seen_release)
    fail("realtime-audio: the tape %s is incomplete", path.c_str());
  if (tape.callbacks != kRealtimeCallbacks || tape.frames != kRealtimeFrames ||
      tape.helpers != kRealtimeHelpers || tape.swap_block != kRealtimeSwapBlock ||
      tape.burst_block != kRealtimeBurstBlock || tape.burst_count != kRealtimeBurstCount ||
      tape.release_block != kRealtimeReleaseBlock)
    fail("realtime-audio: the tape %s does not match the fixed workload", path.c_str());
  return tape;
}

twill::Project make_realtime_project(int variant) {
  twill::Project p;
  p.name = variant == 0 ? "Realtime audit A" : "Realtime audit B";
  p.tempo = 120;
  p.loop = false;
  p.mix.master = variant == 0 ? 0.8f : 0.72f;
  p.mix.eq_low = variant == 0 ? 0.0f : 0.04f;
  p.mix.eq_mid = variant == 0 ? 0.0f : -0.03f;
  p.mix.eq_high = variant == 0 ? 0.0f : 0.05f;
  p.mix.comp_threshold = 0.25f;
  p.mix.reverb_size = 0.5f;
  p.mix.delay_feedback = 0.35f;

  const twill::Tick length = 48 * twill::kTicksPerQuarter;
  {
    twill::Track t;
    t.name = "Steady";
    t.macro.engine = 8;
    t.voices = 2;
    t.level = variant == 0 ? 0.12f : 0.11f;
    t.pan = -0.2f;
    t.send_chorus = 0.08f;
    t.send_delay = 0.06f;
    t.send_reverb = 0.04f;
    p.tracks.push_back(t);
    twill::Clip& clip = p.add_clip(0, length);
    clip.name = "Steady clip";
    for (int i = 0; i < 48; ++i) {
      twill::Note note;
      note.id = clip.next_note_id++;
      note.start = twill::Tick(i) * twill::kTicksPerQuarter;
      note.length = twill::kTicksPerQuarter / 2;
      note.pitch = uint8_t(48 + (i % 4) * 4);
      note.velocity = 90;
      clip.notes.push_back(note);
    }
    clip.sort();
    p.tracks[0].arrangement.push_back({0, clip.id, 0, clip.length});
  }
  {
    twill::Track t;
    t.name = "Automation";
    t.macro.engine = 6;
    t.voices = 2;
    t.level = variant == 0 ? 0.08f : 0.09f;
    t.pan = 0.2f;
    t.send_chorus = 0.05f;
    t.send_delay = 0.08f;
    t.send_reverb = 0.06f;
    p.tracks.push_back(t);
    twill::Clip& clip = p.add_clip(1, length);
    clip.name = "Automation clip";
    for (int i = 0; i < 12; ++i) {
      for (int pitch : {55, 62}) {
        twill::Note note;
        note.id = clip.next_note_id++;
        note.start = twill::Tick(i * 4) * twill::kTicksPerQuarter;
        note.length = 2 * twill::kTicksPerQuarter;
        note.pitch = uint8_t(pitch);
        note.velocity = 96;
        clip.notes.push_back(note);
      }
    }
    clip.sort();
    twill::Lane cutoff;
    cutoff.param = twill::kParamCutoff;
    cutoff.points = {{0, 0.25f}, {24 * twill::kTicksPerQuarter, 0.75f}, {length, 0.35f}};
    clip.lanes.push_back(std::move(cutoff));
    twill::Lane level;
    level.param = twill::kParamLevel;
    level.points = {{0, variant == 0 ? 0.07f : 0.09f}, {length, 0.12f}};
    clip.lanes.push_back(std::move(level));
    twill::Lane pan;
    pan.param = twill::kParamPan;
    pan.points = {{0, -0.4f}, {length, 0.4f}};
    clip.lanes.push_back(std::move(pan));
    twill::Lane feedback;
    feedback.param = twill::kParamDelayFeedback;
    feedback.points = {{0, 0.2f}, {24 * twill::kTicksPerQuarter, 0.5f}, {length, 0.3f}};
    clip.lanes.push_back(std::move(feedback));
    p.tracks[1].arrangement.push_back({0, clip.id, 0, clip.length});
  }
  {
    twill::Track t;
    t.name = "Burst";
    t.macro.engine = 8;
    t.voices = 8;
    t.level = variant == 0 ? 0.06f : 0.07f;
    t.pan = 0.1f;
    t.send_chorus = 0.04f;
    t.send_delay = 0.05f;
    t.send_reverb = 0.03f;
    p.tracks.push_back(t);
  }
  return p;
}

uint64_t audit_value(const twill::perf::AuditMatrix& matrix, twill::perf::AuditRole role,
                     twill::perf::AuditOp op, twill::perf::AuditSite site) {
  return matrix.count[size_t(role)][size_t(op)][size_t(site)];
}

uint64_t audit_role_op(const twill::perf::AuditMatrix& matrix, twill::perf::AuditRole role,
                       twill::perf::AuditOp op) {
  uint64_t sum = 0;
  for (size_t site = 0; site < twill::perf::kAuditSiteCount; ++site)
    sum += matrix.count[size_t(role)][size_t(op)][site];
  return sum;
}

void print_realtime_diagnostics(const char* label, const twill::perf::AuditMatrix& matrix) {
  for (size_t role = 0; role < twill::perf::kAuditRoleCount; ++role)
    for (size_t op = 0; op < twill::perf::kAuditOpCount; ++op)
      for (size_t site = 0; site < twill::perf::kAuditSiteCount; ++site) {
        const uint64_t value = matrix.count[role][op][site];
        if (!value) continue;
        std::fprintf(stderr, "AUDIT %s role=%s op=%s site=%s count=%" PRIu64 "\n", label,
                     twill::perf::audit_role_name(twill::perf::AuditRole(role)),
                     twill::perf::audit_op_name(twill::perf::AuditOp(op)),
                     twill::perf::audit_site_name(twill::perf::AuditSite(site)), value);
      }
}

bool realtime_site_allowed(twill::perf::AuditRole role, twill::perf::AuditOp op, twill::perf::AuditSite site) {
  if (role == twill::perf::AuditRole::Helper && op == twill::perf::AuditOp::BlockingWait &&
      site == twill::perf::AuditSite::HelperIdleWait)
    return true;
  if (role == twill::perf::AuditRole::SafeProducer && op == twill::perf::AuditOp::BlockingWait &&
      site == twill::perf::AuditSite::SafeProducerSpaceWait)
    return true;
  if (role == twill::perf::AuditRole::SafeProducer && op == twill::perf::AuditOp::PollFail &&
      (site == twill::perf::AuditSite::SnapshotIncomingPoll || site == twill::perf::AuditSite::CommandPoll))
    return true;
  return false;
}

bool validate_realtime_roles(const char* label, const twill::perf::AuditMatrix& matrix,
                             std::initializer_list<twill::perf::AuditRole> roles) {
  for (const twill::perf::AuditRole role : roles) {
    for (size_t op = 0; op < twill::perf::kAuditOpCount; ++op)
      for (size_t site = 0; site < twill::perf::kAuditSiteCount; ++site) {
        const uint64_t value = matrix.count[size_t(role)][op][site];
        if (!value) continue;
        if (realtime_site_allowed(role, twill::perf::AuditOp(op), twill::perf::AuditSite(site))) continue;
        fail("realtime-audio: %s unexpected role=%s op=%s site=%s count=%" PRIu64, label,
             twill::perf::audit_role_name(role), twill::perf::audit_op_name(twill::perf::AuditOp(op)),
             twill::perf::audit_site_name(twill::perf::AuditSite(site)), value);
      }
  }
  return true;
}

struct RealtimeControls {
  std::string inject;
  void* allocated = nullptr;
  void* c_allocated = nullptr;
  std::mutex lock;
  std::condition_variable cond;
  std::mutex cond_mutex;
  sem_t cond_go;
  std::thread cond_notifier;
  int fd = -1;

  RealtimeControls(const std::string& name, const std::string& expected_path) : inject(name) {
    if (inject.empty() || inject == "control-alloc" || inject == "control-free" ||
        inject == "control-lock" || inject == "control-wait" || inject == "control-io" ||
        inject == "control-malloc" || inject == "control-cfree" || inject == "control-calloc" ||
        inject == "control-realloc" || inject == "control-cond-wait" ||
        inject == "control-size-mismatch") {
    } else {
      fail("realtime-audio: unknown injection %s", inject.c_str());
    }
    if (inject == "control-free") allocated = ::operator new(64);
    if (inject == "control-cfree") c_allocated = std::malloc(64);
    if (inject == "control-realloc") c_allocated = std::malloc(32);
    if (inject == "control-cond-wait") {
      if (sem_init(&cond_go, 0, 0) != 0) fail("realtime-audio: cannot create the condition control semaphore");
      cond_notifier = std::thread([this] {
        sem_wait(&cond_go);
        while (!cond_mutex.try_lock()) std::this_thread::yield();
        cond_mutex.unlock();
        cond.notify_one();
      });
    }
    if (inject == "control-io") {
      fd = ::open(expected_path.c_str(), O_RDONLY);
      if (fd < 0) fail("realtime-audio: cannot open %s for the I/O control", expected_path.c_str());
    }
  }

  ~RealtimeControls() {
    if (cond_notifier.joinable()) {
      cond_notifier.join();
      sem_destroy(&cond_go);
    }
    if (allocated) ::operator delete(allocated);
    if (c_allocated) std::free(c_allocated);
    if (fd >= 0) ::close(fd);
  }

  void apply(int block) {
    if (inject.empty() || block != kRealtimeSwapBlock) return;
    if (inject == "control-alloc") {
      allocated = ::operator new(64);
    } else if (inject == "control-free") {
      ::operator delete(allocated);
      allocated = nullptr;
    } else if (inject == "control-malloc") {
      c_allocated = std::malloc(64);
    } else if (inject == "control-cfree") {
      std::free(c_allocated);
      c_allocated = nullptr;
    } else if (inject == "control-calloc") {
      c_allocated = std::calloc(1, 64);
    } else if (inject == "control-realloc") {
      c_allocated = std::realloc(c_allocated, 64);
    } else if (inject == "control-lock") {
      lock.lock();
      lock.unlock();
    } else if (inject == "control-wait") {
      std::this_thread::sleep_for(std::chrono::microseconds(1));
    } else if (inject == "control-cond-wait") {
      std::unique_lock<std::mutex> guard(cond_mutex);
      sem_post(&cond_go);
      cond.wait(guard);
    } else if (inject == "control-io") {
      char byte = 0;
      const ssize_t got = ::read(fd, &byte, 1);
      if (got < 0) fail("realtime-audio: the I/O control read failed");
    }
  }

  void after_callback(int block) {
    if (block != kRealtimeSwapBlock) return;
    if (inject == "control-alloc" && allocated) {
      ::operator delete(allocated);
      allocated = nullptr;
    }
    if ((inject == "control-malloc" || inject == "control-calloc" || inject == "control-realloc") && c_allocated) {
      std::free(c_allocated);
      c_allocated = nullptr;
    }
  }
};

struct RealtimeResult {
  twill::perf::AuditMatrix audit;
  uint64_t callbacks = 0;
  uint64_t frames = 0;
  uint64_t blocks = 0;
  uint64_t notes_started = 0;
  uint64_t voice_requests = 0;
  uint64_t snapshot_submits = 0;
  uint64_t snapshot_deletes = 0;
  uint64_t audio_hash = 0;
  uint64_t deliveries = 0;
  bool clean_shutdown = false;
  bool audio_identical = true;
};

RealtimeResult run_realtime_direct(const RealtimeTape& tape, std::vector<float>& direct_audio,
                                   const std::string& expected_path, const std::string& inject) {
  direct_audio.assign(size_t(tape.callbacks) * size_t(tape.frames) * 2, 0.0f);
  const twill::Project project_a = make_realtime_project(0);
  const twill::Project project_b = make_realtime_project(1);
  std::unique_ptr<twill::Snapshot> snap_a = twill::build_snapshot(project_a, kRealtimeTracks, 1);
  std::unique_ptr<twill::Snapshot> snap_b = twill::build_snapshot(project_b, kRealtimeTracks, 2);
  std::unique_ptr<twill::Engine> engine = std::make_unique<twill::Engine>(kRealtimeMaxVoices);
  engine->start_workers(tape.helpers, nullptr, nullptr, false);
  engine->submit(std::move(snap_a));
  engine->play();
  RealtimeControls controls(inject, expected_path);
  twill::perf::reset();
  twill::perf::reset_audit();
  for (int block = 0; block < tape.callbacks; ++block) {
    if (block == tape.swap_block) {
      twill::perf::AuditRoleScope role(twill::perf::AuditRole::Producer);
      engine->submit(std::move(snap_b));
    }
    if (block == tape.burst_block) {
      twill::perf::AuditRoleScope role(twill::perf::AuditRole::Producer);
      for (int i = 0; i < tape.burst_count; ++i) engine->live_note(kRealtimeBurstTrack, uint8_t(48 + i), 100);
    }
    if (block == tape.release_block) {
      twill::perf::AuditRoleScope role(twill::perf::AuditRole::Producer);
      for (int i = 0; i < tape.burst_count; ++i) engine->live_note(kRealtimeBurstTrack, uint8_t(48 + i), 0);
    }
    {
      twill::perf::AuditRoleScope role(twill::perf::AuditRole::Callback);
      engine->render(&direct_audio[size_t(block) * size_t(tape.frames) * 2], tape.frames);
      controls.apply(block);
    }
    controls.after_callback(block);
  }
  twill::perf::AuditMatrix audit;
  twill::perf::snapshot_audit(audit);
  print_realtime_diagnostics("direct", audit);
  RealtimeResult result;
  result.audit = audit;
  result.callbacks = uint64_t(tape.callbacks);
  result.frames = uint64_t(tape.callbacks) * uint64_t(tape.frames);
  result.blocks = twill::perf::read(twill::perf::kEngineBlocks);
  result.notes_started = twill::perf::read(twill::perf::kEngineNotesStarted);
  result.voice_requests = twill::perf::read(twill::perf::kEngineVoiceRequests);
  result.snapshot_submits = twill::perf::read(twill::perf::kEngineSnapshotsSubmitted);
  result.audio_hash = fnv1a(1469598103934665603ull, direct_audio.data(), direct_audio.size() * sizeof(float));
  const uint64_t expected_deletes = 1 + result.snapshot_submits;
  {
    twill::perf::AuditRoleScope role(twill::perf::AuditRole::Teardown);
    engine->collect_garbage();
    engine.reset();
  }
  result.snapshot_deletes = twill::perf::read(twill::perf::kEngineSnapshotsDeleted);
  result.clean_shutdown = result.snapshot_deletes == expected_deletes && result.blocks == result.callbacks;
  return result;
}

struct SafeProducerArgs {
  twill::Engine* engine = nullptr;
  twill::SafeSlotQueue<kRealtimeSlots>* queue = nullptr;
  float* pcm = nullptr;
  int frames = 0;
  int callbacks = 0;
  int swap_block = 0;
  int burst_block = 0;
  int burst_count = 0;
  int release_block = 0;
  std::unique_ptr<twill::Snapshot> snapshot_b;
  sem_t* space = nullptr;
  sem_t* ready = nullptr;
  sem_t* progress = nullptr;
  sem_t* start = nullptr;
  sem_t* thread_ready = nullptr;
};

void realtime_safe_producer(SafeProducerArgs* args) {
  sem_post(args->thread_ready);
  sem_wait(args->start);
  twill::perf::AuditRoleScope role(twill::perf::AuditRole::SafeProducer);
  for (int block = 0; block < args->callbacks; ++block) {
    if (sem_wait(args->space) != 0) fail("realtime-audio: safe producer space wait failed");
    if (block == args->swap_block) {
      twill::perf::AuditRoleScope producer(twill::perf::AuditRole::Producer);
      args->engine->submit(std::move(args->snapshot_b));
    }
    if (block == args->burst_block) {
      twill::perf::AuditRoleScope producer(twill::perf::AuditRole::Producer);
      for (int i = 0; i < args->burst_count; ++i)
        args->engine->live_note(kRealtimeBurstTrack, uint8_t(48 + i), 100);
    }
    if (block == args->release_block) {
      twill::perf::AuditRoleScope producer(twill::perf::AuditRole::Producer);
      for (int i = 0; i < args->burst_count; ++i)
        args->engine->live_note(kRealtimeBurstTrack, uint8_t(48 + i), 0);
    }
    size_t slot = 0;
    if (!args->queue->try_acquire_write(slot)) {
      twill::perf::record(twill::perf::AuditOp::PollFail, twill::perf::AuditSite::SafeProducerSpaceWait);
      sem_post(args->space);
      continue;
    }
    float* out = args->pcm + slot * size_t(args->frames) * 2;
    args->engine->render(out, args->frames);
    args->queue->commit_write();
    sem_post(args->ready);
    sem_post(args->progress);
  }
}

RealtimeResult run_realtime_safe(const RealtimeTape& tape, const std::vector<float>& direct_audio,
                                 const std::string& inject) {
  const twill::Project project_a = make_realtime_project(0);
  const twill::Project project_b = make_realtime_project(1);
  std::unique_ptr<twill::Snapshot> snap_a = twill::build_snapshot(project_a, kRealtimeTracks, 1);
  std::unique_ptr<twill::Snapshot> snap_b = twill::build_snapshot(project_b, kRealtimeTracks, 2);
  std::unique_ptr<twill::Engine> engine = std::make_unique<twill::Engine>(kRealtimeMaxVoices);
  engine->start_workers(tape.helpers, nullptr, nullptr, false);
  engine->submit(std::move(snap_a));
  engine->play();
  std::vector<float> pcm(size_t(kRealtimeSlots) * size_t(tape.frames) * 2, 0.0f);
  std::vector<float> block(size_t(tape.frames) * 2, 0.0f);
  twill::SafeSlotQueue<kRealtimeSlots> queue;
  sem_t space, ready, progress, start, thread_ready;
  if (sem_init(&space, 0, kRealtimeSlots) != 0 || sem_init(&ready, 0, 0) != 0 ||
      sem_init(&progress, 0, 0) != 0 || sem_init(&start, 0, 0) != 0 ||
      sem_init(&thread_ready, 0, 0) != 0)
    fail("realtime-audio: cannot create the safe delivery semaphores");
  SafeProducerArgs args;
  args.engine = engine.get();
  args.queue = &queue;
  args.pcm = pcm.data();
  args.frames = tape.frames;
  args.callbacks = tape.callbacks;
  args.swap_block = tape.swap_block;
  args.burst_block = tape.burst_block;
  args.burst_count = tape.burst_count;
  args.release_block = tape.release_block;
  args.snapshot_b = std::move(snap_b);
  args.space = &space;
  args.ready = &ready;
  args.progress = &progress;
  args.start = &start;
  args.thread_ready = &thread_ready;
  std::thread producer(realtime_safe_producer, &args);
  if (sem_wait(&thread_ready) != 0) fail("realtime-audio: safe producer did not start");
  twill::perf::reset();
  twill::perf::reset_audit();
  sem_post(&start);
  uint64_t progress_tokens = 0;
  uint64_t deliveries = 0;
  uint64_t safe_hash = 1469598103934665603ull;
  bool identical = true;
  for (int index = 0; index < tape.callbacks; ++index) {
    while (progress_tokens < uint64_t(index + 1)) {
      if (sem_wait(&progress) != 0) fail("realtime-audio: safe producer progress failed");
      ++progress_tokens;
    }
    {
      twill::perf::AuditRoleScope role(twill::perf::AuditRole::Callback);
      if (inject == "control-size-mismatch" && index == kRealtimeSwapBlock)
        twill::perf::record(twill::perf::AuditOp::PollFail, twill::perf::AuditSite::SafeDeviceSizeMismatch);
      size_t slot = 0;
      if (sem_trywait(&ready) != 0) {
        twill::perf::record(twill::perf::AuditOp::PollFail, twill::perf::AuditSite::SafeDeviceEmptyPoll);
        std::fill(block.begin(), block.end(), 0.0f);
      } else if (!queue.try_acquire_read(slot)) {
        twill::perf::record(twill::perf::AuditOp::PollFail, twill::perf::AuditSite::SafeDeviceEmptyPoll);
        sem_post(&space);
        std::fill(block.begin(), block.end(), 0.0f);
      } else {
        std::memcpy(block.data(), pcm.data() + slot * size_t(tape.frames) * 2, block.size() * sizeof(float));
        queue.release_read();
        sem_post(&space);
        ++deliveries;
      }
    }
    if (std::memcmp(block.data(), direct_audio.data() + size_t(index) * size_t(tape.frames) * 2,
                    block.size() * sizeof(float)) != 0)
      identical = false;
    safe_hash = fnv1a(safe_hash, block.data(), block.size() * sizeof(float));
  }
  twill::perf::AuditMatrix audit;
  twill::perf::snapshot_audit(audit);
  print_realtime_diagnostics("safe", audit);
  RealtimeResult result;
  result.audit = audit;
  result.callbacks = uint64_t(tape.callbacks);
  result.frames = uint64_t(tape.callbacks) * uint64_t(tape.frames);
  result.blocks = twill::perf::read(twill::perf::kEngineBlocks);
  result.notes_started = twill::perf::read(twill::perf::kEngineNotesStarted);
  result.voice_requests = twill::perf::read(twill::perf::kEngineVoiceRequests);
  result.snapshot_submits = twill::perf::read(twill::perf::kEngineSnapshotsSubmitted);
  result.audio_hash = safe_hash;
  result.deliveries = deliveries;
  result.audio_identical = identical;
  const uint64_t expected_deletes = 1 + result.snapshot_submits;
  {
    twill::perf::AuditRoleScope role(twill::perf::AuditRole::Teardown);
    producer.join();
    engine->collect_garbage();
    engine.reset();
  }
  result.snapshot_deletes = twill::perf::read(twill::perf::kEngineSnapshotsDeleted);
  result.clean_shutdown = result.snapshot_deletes == expected_deletes && result.blocks == result.callbacks &&
                          !producer.joinable();
  sem_destroy(&space);
  sem_destroy(&ready);
  sem_destroy(&progress);
  sem_destroy(&start);
  sem_destroy(&thread_ready);
  return result;
}

void run_realtime_audio(const std::string& output_path, const std::string& tape_path,
                        const std::string& expected_path, const std::string& inject) {
  const RealtimeTape tape = read_realtime_tape(tape_path);
  bool expected_ok = false;
  const std::string expected = read_text(expected_path, expected_ok);
  if (!expected_ok) fail("realtime-audio: the expected output %s is missing or unreadable", expected_path.c_str());
  std::vector<float> direct_audio;
  const RealtimeResult direct = run_realtime_direct(tape, direct_audio, expected_path, inject);
  const RealtimeResult safe = run_realtime_safe(tape, direct_audio, inject);
  const bool direct_producer_allowed =
      validate_realtime_roles("direct producer", direct.audit, {twill::perf::AuditRole::Producer});
  const bool direct_helper_allowed =
      validate_realtime_roles("direct helper", direct.audit, {twill::perf::AuditRole::Helper});
  const bool safe_producer_allowed = validate_realtime_roles(
      "safe producer", safe.audit, {twill::perf::AuditRole::SafeProducer, twill::perf::AuditRole::Producer});
  const bool safe_helper_allowed =
      validate_realtime_roles("safe helper", safe.audit, {twill::perf::AuditRole::Helper});
  const bool audio_identical = direct.audio_identical && safe.audio_identical && direct.audio_hash == safe.audio_hash;
  if (!audio_identical && inject.empty()) fail("realtime-audio: safe and direct audio differ");

  const uint64_t direct_callback_polls_incoming =
      audit_value(direct.audit, twill::perf::AuditRole::Callback, twill::perf::AuditOp::PollFail,
                  twill::perf::AuditSite::SnapshotIncomingPoll);
  const uint64_t direct_callback_polls_command =
      audit_value(direct.audit, twill::perf::AuditRole::Callback, twill::perf::AuditOp::PollFail,
                  twill::perf::AuditSite::CommandPoll);
  const uint64_t safe_callback_polls_empty =
      audit_value(safe.audit, twill::perf::AuditRole::Callback, twill::perf::AuditOp::PollFail,
                  twill::perf::AuditSite::SafeDeviceEmptyPoll);
  const uint64_t safe_callback_polls_size =
      audit_value(safe.audit, twill::perf::AuditRole::Callback, twill::perf::AuditOp::PollFail,
                  twill::perf::AuditSite::SafeDeviceSizeMismatch);
  const uint64_t safe_producer_waits =
      audit_value(safe.audit, twill::perf::AuditRole::SafeProducer, twill::perf::AuditOp::BlockingWait,
                  twill::perf::AuditSite::SafeProducerSpaceWait);
  const uint64_t safe_producer_polls_space =
      audit_value(safe.audit, twill::perf::AuditRole::SafeProducer, twill::perf::AuditOp::PollFail,
                  twill::perf::AuditSite::SafeProducerSpaceWait);
  const uint64_t safe_producer_polls_incoming =
      audit_value(safe.audit, twill::perf::AuditRole::SafeProducer, twill::perf::AuditOp::PollFail,
                  twill::perf::AuditSite::SnapshotIncomingPoll);
  const uint64_t safe_producer_polls_command =
      audit_value(safe.audit, twill::perf::AuditRole::SafeProducer, twill::perf::AuditOp::PollFail,
                  twill::perf::AuditSite::CommandPoll);

  std::string text = "twill-perf/realtime-audio/1\n";
  text += "callbacks=" + std::to_string(tape.callbacks) + "\n";
  text += "block_frames=" + std::to_string(tape.frames) + "\n";
  text += "direct_audio=fnv1a64:" + hex64(direct.audio_hash) + "\n";
  text += "safe_audio=fnv1a64:" + hex64(safe.audio_hash) + "\n";
  text += "audio_identical=" + std::to_string(audio_identical ? 1 : 0) + "\n";
  text += "direct_blocks=" + std::to_string(direct.blocks) + "\n";
  text += "direct_notes_started=" + std::to_string(direct.notes_started) + "\n";
  text += "direct_voice_requests=" + std::to_string(direct.voice_requests) + "\n";
  text += "direct_snapshot_submits=" + std::to_string(direct.snapshot_submits) + "\n";
  text += "direct_snapshot_deletes=" + std::to_string(direct.snapshot_deletes) + "\n";
  text += "direct_clean_shutdown=" + std::to_string(direct.clean_shutdown ? 1 : 0) + "\n";
  text += "safe_blocks=" + std::to_string(safe.blocks) + "\n";
  text += "safe_notes_started=" + std::to_string(safe.notes_started) + "\n";
  text += "safe_voice_requests=" + std::to_string(safe.voice_requests) + "\n";
  text += "safe_snapshot_submits=" + std::to_string(safe.snapshot_submits) + "\n";
  text += "safe_snapshot_deletes=" + std::to_string(safe.snapshot_deletes) + "\n";
  text += "safe_clean_shutdown=" + std::to_string(safe.clean_shutdown ? 1 : 0) + "\n";
  text += "safe_deliveries=" + std::to_string(safe.deliveries) + "\n";
  text += "direct_callback_incoming_poll_failures=" + std::to_string(direct_callback_polls_incoming) + "\n";
  text += "direct_callback_command_poll_failures=" + std::to_string(direct_callback_polls_command) + "\n";
  text += "safe_callback_empty_poll_failures=" + std::to_string(safe_callback_polls_empty) + "\n";
  text += "safe_callback_size_mismatch_polls=" + std::to_string(safe_callback_polls_size) + "\n";
  text += "safe_producer_space_waits=" + std::to_string(safe_producer_waits) + "\n";
  text += "safe_producer_space_poll_failures=" + std::to_string(safe_producer_polls_space) + "\n";
  text += "safe_producer_incoming_poll_failures=" + std::to_string(safe_producer_polls_incoming) + "\n";
  text += "safe_producer_command_poll_failures=" + std::to_string(safe_producer_polls_command) + "\n";
  if (inject.empty() && text != expected) fail("realtime-audio: the output does not match the expected output");

  Output output(output_path);
  output.text(text);
  output.close();

  const uint64_t direct_callback_allocations =
      audit_role_op(direct.audit, twill::perf::AuditRole::Callback, twill::perf::AuditOp::Allocation);
  const uint64_t direct_callback_frees =
      audit_role_op(direct.audit, twill::perf::AuditRole::Callback, twill::perf::AuditOp::Free);
  const uint64_t direct_callback_locks =
      audit_role_op(direct.audit, twill::perf::AuditRole::Callback, twill::perf::AuditOp::BlockingLock);
  const uint64_t direct_callback_waits =
      audit_role_op(direct.audit, twill::perf::AuditRole::Callback, twill::perf::AuditOp::BlockingWait);
  const uint64_t direct_callback_io =
      audit_role_op(direct.audit, twill::perf::AuditRole::Callback, twill::perf::AuditOp::Io);
  const uint64_t direct_callback_polls =
      audit_role_op(direct.audit, twill::perf::AuditRole::Callback, twill::perf::AuditOp::PollFail);
  const uint64_t safe_callback_allocations =
      audit_role_op(safe.audit, twill::perf::AuditRole::Callback, twill::perf::AuditOp::Allocation);
  const uint64_t safe_callback_frees =
      audit_role_op(safe.audit, twill::perf::AuditRole::Callback, twill::perf::AuditOp::Free);
  const uint64_t safe_callback_locks =
      audit_role_op(safe.audit, twill::perf::AuditRole::Callback, twill::perf::AuditOp::BlockingLock);
  const uint64_t safe_callback_waits =
      audit_role_op(safe.audit, twill::perf::AuditRole::Callback, twill::perf::AuditOp::BlockingWait);
  const uint64_t safe_callback_io =
      audit_role_op(safe.audit, twill::perf::AuditRole::Callback, twill::perf::AuditOp::Io);
  const uint64_t safe_callback_polls =
      audit_role_op(safe.audit, twill::perf::AuditRole::Callback, twill::perf::AuditOp::PollFail);
  const uint64_t safe_producer_allocations =
      audit_role_op(safe.audit, twill::perf::AuditRole::SafeProducer, twill::perf::AuditOp::Allocation);
  const uint64_t safe_producer_frees =
      audit_role_op(safe.audit, twill::perf::AuditRole::SafeProducer, twill::perf::AuditOp::Free);
  const uint64_t safe_producer_locks =
      audit_role_op(safe.audit, twill::perf::AuditRole::SafeProducer, twill::perf::AuditOp::BlockingLock);
  const uint64_t safe_producer_waits_total =
      audit_role_op(safe.audit, twill::perf::AuditRole::SafeProducer, twill::perf::AuditOp::BlockingWait);
  const uint64_t safe_producer_io =
      audit_role_op(safe.audit, twill::perf::AuditRole::SafeProducer, twill::perf::AuditOp::Io);
  const uint64_t safe_producer_polls =
      audit_role_op(safe.audit, twill::perf::AuditRole::SafeProducer, twill::perf::AuditOp::PollFail);

  std::vector<Count> counts;
  std::vector<Unit> units;
  auto add = [&](const char* name, uint64_t value, const char* unit) {
    counts.push_back(Count{name, value});
    units.push_back(Unit{name, unit});
  };
  add("callbacks", uint64_t(tape.callbacks), "audio_callback_request");
  add("block_frames", uint64_t(tape.frames), "frame");
  add("audio_frames", direct.frames + safe.frames, "frame");
  add("audio_identical", audio_identical ? 1u : 0u, "boolean");
  add("direct_blocks", direct.blocks, "audio_callback");
  add("direct_notes_started", direct.notes_started, "note");
  add("direct_voice_requests", direct.voice_requests, "voice_request");
  add("direct_snapshot_submits", direct.snapshot_submits, "snapshot");
  add("direct_snapshot_deletes", direct.snapshot_deletes, "snapshot");
  add("direct_clean_shutdown", direct.clean_shutdown ? 1u : 0u, "boolean");
  add("direct_callback_allocations", direct_callback_allocations, "allocation");
  add("direct_callback_frees", direct_callback_frees, "free");
  add("direct_callback_blocking_locks", direct_callback_locks, "blocking_lock");
  add("direct_callback_blocking_waits", direct_callback_waits, "blocking_wait");
  add("direct_callback_io", direct_callback_io, "io_operation");
  add("direct_producer_audit_allowed", direct_producer_allowed ? 1u : 0u, "boolean");
  add("direct_helper_audit_allowed", direct_helper_allowed ? 1u : 0u, "boolean");
  add("direct_callback_poll_failures", direct_callback_polls, "nonblocking_poll_failure");
  add("direct_callback_incoming_poll_failures", direct_callback_polls_incoming, "nonblocking_poll_failure");
  add("direct_callback_command_poll_failures", direct_callback_polls_command, "nonblocking_poll_failure");
  add("safe_blocks", safe.blocks, "audio_callback");
  add("safe_notes_started", safe.notes_started, "note");
  add("safe_voice_requests", safe.voice_requests, "voice_request");
  add("safe_snapshot_submits", safe.snapshot_submits, "snapshot");
  add("safe_snapshot_deletes", safe.snapshot_deletes, "snapshot");
  add("safe_clean_shutdown", safe.clean_shutdown ? 1u : 0u, "boolean");
  add("safe_deliveries", safe.deliveries, "delivery");
  add("safe_callback_allocations", safe_callback_allocations, "allocation");
  add("safe_callback_frees", safe_callback_frees, "free");
  add("safe_callback_blocking_locks", safe_callback_locks, "blocking_lock");
  add("safe_callback_blocking_waits", safe_callback_waits, "blocking_wait");
  add("safe_callback_io", safe_callback_io, "io_operation");
  add("safe_producer_audit_allowed", safe_producer_allowed ? 1u : 0u, "boolean");
  add("safe_helper_audit_allowed", safe_helper_allowed ? 1u : 0u, "boolean");
  add("safe_callback_poll_failures", safe_callback_polls, "nonblocking_poll_failure");
  add("safe_callback_empty_poll_failures", safe_callback_polls_empty, "nonblocking_poll_failure");
  add("safe_callback_size_mismatch_polls", safe_callback_polls_size, "nonblocking_poll_failure");
  add("safe_producer_allocations", safe_producer_allocations, "allocation");
  add("safe_producer_frees", safe_producer_frees, "free");
  add("safe_producer_blocking_locks", safe_producer_locks, "blocking_lock");
  add("safe_producer_blocking_waits", safe_producer_waits_total, "blocking_wait");
  add("safe_producer_io", safe_producer_io, "io_operation");
  add("safe_producer_poll_failures", safe_producer_polls, "nonblocking_poll_failure");
  add("safe_producer_space_waits", safe_producer_waits, "blocking_wait");
  add("safe_producer_space_poll_failures", safe_producer_polls_space, "nonblocking_poll_failure");
  add("safe_producer_incoming_poll_failures", safe_producer_polls_incoming, "nonblocking_poll_failure");
  add("safe_producer_command_poll_failures", safe_producer_polls_command, "nonblocking_poll_failure");
  print_measurement("realtime-audio", units, counts, {}, output.bytes);
}


struct SteadyNoteSpec {
  int track = 0;
  int start_tick = 0;
  int length_ticks = 0;
  int pitch = 60;
  int velocity = 100;
  int period = 0;
  int count = 1;
};

struct SteadyTrackSpec {
  int filter = 1;
  float resonance = 0;
  float drive = 0;
  float harmonics = 0;
  int cutoff_offset = 0;
  int timbre_offset = 0;
};

struct SteadyScenarioSpec {
  int updates = 0;
  float tempo = 0;
  int filter = 1;
  float cutoff = 0;
  float resonance = 0;
  float drive = 0;
  float harmonics = 0;
  float attack = 0;
  float decay = 0;
  float sustain = 0;
  float release = 0;
  float lfo_depth = 0;
  float lfo_rate = 0;
  float cutoff_min = 0;
  float cutoff_span = 0;
  int cutoff_mul = 1;
  int cutoff_mod = 2;
  float timbre_min = 0;
  float timbre_span = 0;
  int timbre_mul = 1;
  int timbre_mod = 2;
  std::vector<std::pair<int, float>> changes;
};

struct SteadyFixture {
  SteadyScenarioSpec constant;
  SteadyScenarioSpec changed;
  SteadyScenarioSpec automated;
  SteadyTrackSpec tracks[3];
  bool has_track[3] = {};
  std::vector<SteadyNoteSpec> notes;
};

bool parse_float(const std::string& text, float& out) {
  if (text.empty()) return false;
  errno = 0;
  char* end = nullptr;
  const float value = std::strtof(text.c_str(), &end);
  if (errno != 0 || end != text.c_str() + text.size() || !std::isfinite(value)) return false;
  out = value;
  return true;
}

std::pair<std::string, std::string> steady_key_value(const std::string& token, const std::string& line) {
  const size_t at = token.find('=');
  if (at == std::string::npos || at == 0 || at + 1 == token.size())
    fail("steady-voices: bad fixture token: %s", line.c_str());
  return {token.substr(0, at), token.substr(at + 1)};
}

void steady_scenario_value(SteadyScenarioSpec& s, const std::string& key, const std::string& value,
                           const std::string& line) {
  if (key == "updates") {
    if (!parse_int(value, s.updates) || s.updates <= 0) fail("steady-voices: bad updates: %s", line.c_str());
  } else if (key == "tempo") {
    if (!parse_float(value, s.tempo) || s.tempo <= 0) fail("steady-voices: bad tempo: %s", line.c_str());
  } else if (key == "filter") {
    if (!parse_int(value, s.filter) || s.filter < 0 || s.filter > 4) fail("steady-voices: bad filter: %s", line.c_str());
  } else if (key == "cutoff") {
    if (!parse_float(value, s.cutoff) || s.cutoff < 0 || s.cutoff > 1) fail("steady-voices: bad cutoff: %s", line.c_str());
  } else if (key == "resonance") {
    if (!parse_float(value, s.resonance) || s.resonance < 0 || s.resonance > 1)
      fail("steady-voices: bad resonance: %s", line.c_str());
  } else if (key == "drive") {
    if (!parse_float(value, s.drive) || s.drive < 0 || s.drive > 1) fail("steady-voices: bad drive: %s", line.c_str());
  } else if (key == "harmonics") {
    if (!parse_float(value, s.harmonics) || s.harmonics < 0 || s.harmonics > 1)
      fail("steady-voices: bad harmonics: %s", line.c_str());
  } else if (key == "attack") {
    if (!parse_float(value, s.attack) || s.attack < 0 || s.attack > 1) fail("steady-voices: bad attack: %s", line.c_str());
  } else if (key == "decay") {
    if (!parse_float(value, s.decay) || s.decay < 0 || s.decay > 1) fail("steady-voices: bad decay: %s", line.c_str());
  } else if (key == "sustain") {
    if (!parse_float(value, s.sustain) || s.sustain < 0 || s.sustain > 1) fail("steady-voices: bad sustain: %s", line.c_str());
  } else if (key == "release") {
    if (!parse_float(value, s.release) || s.release < 0 || s.release > 1) fail("steady-voices: bad release: %s", line.c_str());
  } else if (key == "lfo_depth") {
    if (!parse_float(value, s.lfo_depth) || s.lfo_depth < -1 || s.lfo_depth > 1)
      fail("steady-voices: bad lfo depth: %s", line.c_str());
  } else if (key == "lfo_rate") {
    if (!parse_float(value, s.lfo_rate) || s.lfo_rate < 0 || s.lfo_rate > 1) fail("steady-voices: bad lfo rate: %s", line.c_str());
  } else if (key == "cutoff_min") {
    if (!parse_float(value, s.cutoff_min) || s.cutoff_min < 0 || s.cutoff_min > 1)
      fail("steady-voices: bad cutoff minimum: %s", line.c_str());
  } else if (key == "cutoff_span") {
    if (!parse_float(value, s.cutoff_span) || s.cutoff_span < 0 || s.cutoff_span > 1)
      fail("steady-voices: bad cutoff span: %s", line.c_str());
  } else if (key == "cutoff_mul") {
    if (!parse_int(value, s.cutoff_mul) || s.cutoff_mul <= 0) fail("steady-voices: bad cutoff multiplier: %s", line.c_str());
  } else if (key == "cutoff_mod") {
    if (!parse_int(value, s.cutoff_mod) || s.cutoff_mod < 2) fail("steady-voices: bad cutoff modulus: %s", line.c_str());
  } else if (key == "timbre_min") {
    if (!parse_float(value, s.timbre_min) || s.timbre_min < 0 || s.timbre_min > 1)
      fail("steady-voices: bad timbre minimum: %s", line.c_str());
  } else if (key == "timbre_span") {
    if (!parse_float(value, s.timbre_span) || s.timbre_span < 0 || s.timbre_span > 1)
      fail("steady-voices: bad timbre span: %s", line.c_str());
  } else if (key == "timbre_mul") {
    if (!parse_int(value, s.timbre_mul) || s.timbre_mul <= 0) fail("steady-voices: bad timbre multiplier: %s", line.c_str());
  } else if (key == "timbre_mod") {
    if (!parse_int(value, s.timbre_mod) || s.timbre_mod < 2) fail("steady-voices: bad timbre modulus: %s", line.c_str());
  } else {
    fail("steady-voices: unknown scenario key %s in: %s", key.c_str(), line.c_str());
  }
}

void steady_track_value(SteadyTrackSpec& t, const std::string& key, const std::string& value,
                        const std::string& line) {
  if (key == "filter") {
    if (!parse_int(value, t.filter) || t.filter < 0 || t.filter > 4) fail("steady-voices: bad track filter: %s", line.c_str());
  } else if (key == "resonance") {
    if (!parse_float(value, t.resonance) || t.resonance < 0 || t.resonance > 1)
      fail("steady-voices: bad track resonance: %s", line.c_str());
  } else if (key == "drive") {
    if (!parse_float(value, t.drive) || t.drive < 0 || t.drive > 1) fail("steady-voices: bad track drive: %s", line.c_str());
  } else if (key == "harmonics") {
    if (!parse_float(value, t.harmonics) || t.harmonics < 0 || t.harmonics > 1)
      fail("steady-voices: bad track harmonics: %s", line.c_str());
  } else if (key == "cutoff_offset") {
    if (!parse_int(value, t.cutoff_offset)) fail("steady-voices: bad track cutoff offset: %s", line.c_str());
  } else if (key == "timbre_offset") {
    if (!parse_int(value, t.timbre_offset)) fail("steady-voices: bad track timbre offset: %s", line.c_str());
  } else {
    fail("steady-voices: unknown track key %s in: %s", key.c_str(), line.c_str());
  }
}

SteadyFixture read_steady_fixture(const std::string& path) {
  bool ok = false;
  const std::string text = read_text(path, ok);
  if (!ok) fail("steady-voices: the fixture %s is missing or unreadable", path.c_str());
  SteadyFixture fixture;
  bool header = false, got_constant = false, got_changed = false, got_automated = false;
  for (const std::string& line : split_lines(text)) {
    if (line.empty() || line[0] == '#') continue;
    const std::vector<std::string> parts = words(line);
    if (parts.empty()) continue;
    if (!header) {
      if (line != "twill-perf/steady-voices/1") fail("steady-voices: bad fixture header: %s", line.c_str());
      header = true;
      continue;
    }
    const std::string& kind = parts[0];
    if (kind == "constant") {
      if (got_constant) fail("steady-voices: duplicate constant section");
      got_constant = true;
      for (size_t i = 1; i < parts.size(); ++i) {
        const auto kv = steady_key_value(parts[i], line);
        steady_scenario_value(fixture.constant, kv.first, kv.second, line);
      }
    } else if (kind == "changed") {
      if (got_changed) fail("steady-voices: duplicate changed section");
      got_changed = true;
      for (size_t i = 1; i < parts.size(); ++i) {
        const auto kv = steady_key_value(parts[i], line);
        steady_scenario_value(fixture.changed, kv.first, kv.second, line);
      }
    } else if (kind == "automated") {
      if (got_automated) fail("steady-voices: duplicate automated section");
      got_automated = true;
      for (size_t i = 1; i < parts.size(); ++i) {
        const auto kv = steady_key_value(parts[i], line);
        steady_scenario_value(fixture.automated, kv.first, kv.second, line);
      }
    } else if (kind == "change") {
      int update = -1;
      bool has_update = false;
      float cutoff = 0;
      bool has_cutoff = false;
      for (size_t i = 1; i < parts.size(); ++i) {
        const auto kv = steady_key_value(parts[i], line);
        if (kv.first == "update") {
          if (!parse_int(kv.second, update) || update < 0) fail("steady-voices: bad change update: %s", line.c_str());
          has_update = true;
        } else if (kv.first == "cutoff") {
          if (!parse_float(kv.second, cutoff) || cutoff < 0 || cutoff > 1)
            fail("steady-voices: bad change cutoff: %s", line.c_str());
          has_cutoff = true;
        } else {
          fail("steady-voices: unknown change key %s in: %s", kv.first.c_str(), line.c_str());
        }
      }
      if (!has_update || !has_cutoff) fail("steady-voices: incomplete change line: %s", line.c_str());
      fixture.changed.changes.push_back({update, cutoff});
    } else if (kind == "track") {
      int index = -1;
      bool has_index = false;
      SteadyTrackSpec spec;
      for (size_t i = 1; i < parts.size(); ++i) {
        const auto kv = steady_key_value(parts[i], line);
        if (kv.first == "index") {
          if (!parse_int(kv.second, index) || index < 0 || index >= 3) fail("steady-voices: bad track index: %s", line.c_str());
          has_index = true;
        } else {
          steady_track_value(spec, kv.first, kv.second, line);
        }
      }
      if (!has_index || fixture.has_track[index]) fail("steady-voices: bad or duplicate track line: %s", line.c_str());
      fixture.tracks[index] = spec;
      fixture.has_track[index] = true;
    } else if (kind == "note") {
      SteadyNoteSpec spec;
      bool has_track = false, has_start = false, has_length = false;
      for (size_t i = 1; i < parts.size(); ++i) {
        const auto kv = steady_key_value(parts[i], line);
        if (kv.first == "track") {
          if (!parse_int(kv.second, spec.track) || spec.track < 0 || spec.track >= 3) fail("steady-voices: bad note track: %s", line.c_str());
          has_track = true;
        } else if (kv.first == "start_tick") {
          if (!parse_int(kv.second, spec.start_tick) || spec.start_tick < 0) fail("steady-voices: bad note start: %s", line.c_str());
          has_start = true;
        } else if (kv.first == "length_ticks") {
          if (!parse_int(kv.second, spec.length_ticks) || spec.length_ticks <= 0) fail("steady-voices: bad note length: %s", line.c_str());
          has_length = true;
        } else if (kv.first == "pitch") {
          if (!parse_int(kv.second, spec.pitch) || spec.pitch < 0 || spec.pitch > 127) fail("steady-voices: bad note pitch: %s", line.c_str());
        } else if (kv.first == "velocity") {
          if (!parse_int(kv.second, spec.velocity) || spec.velocity < 1 || spec.velocity > 127) fail("steady-voices: bad note velocity: %s", line.c_str());
        } else if (kv.first == "period") {
          if (!parse_int(kv.second, spec.period) || spec.period <= 0) fail("steady-voices: bad note period: %s", line.c_str());
        } else if (kv.first == "count") {
          if (!parse_int(kv.second, spec.count) || spec.count <= 0) fail("steady-voices: bad note count: %s", line.c_str());
        } else {
          fail("steady-voices: unknown note key %s in: %s", kv.first.c_str(), line.c_str());
        }
      }
      if (!has_track || !has_start || !has_length) fail("steady-voices: incomplete note line: %s", line.c_str());
      if (spec.count > 1 && spec.period <= 0) fail("steady-voices: repeated note without period: %s", line.c_str());
      fixture.notes.push_back(spec);
    } else {
      fail("steady-voices: unknown fixture line: %s", line.c_str());
    }
  }
  if (!header || !got_constant || !got_changed || !got_automated)
    fail("steady-voices: fixture is missing a workload section");
  if (fixture.constant.changes.size() || fixture.constant.lfo_depth == 0)
    fail("steady-voices: constant workload must have active modulation and no changes");
  std::sort(fixture.changed.changes.begin(), fixture.changed.changes.end());
  if (fixture.changed.changes.size() != 3) fail("steady-voices: changed workload needs three changes");
  for (size_t i = 0; i < fixture.changed.changes.size(); ++i) {
    const auto& c = fixture.changed.changes[i];
    if (c.first < 0 || c.first >= fixture.changed.updates) fail("steady-voices: change update outside workload");
    if (i && c.first <= fixture.changed.changes[i - 1].first) fail("steady-voices: changes must be strictly ordered");
  }
  for (int i = 0; i < 3; ++i)
    if (!fixture.has_track[i]) fail("steady-voices: missing automated track %d", i);
  if (fixture.notes.empty()) fail("steady-voices: automated workload has no notes");
  return fixture;
}

twill::Project steady_fixed_project(const SteadyScenarioSpec& s) {
  twill::Project p;
  p.tempo = s.tempo;
  p.loop = false;
  p.tracks.emplace_back();
  twill::Track& t = p.tracks[0];
  t.instrument = twill::InstrumentType::Macro;
  t.voices = 1;
  t.level = 1;
  t.macro.engine = 8;
  t.macro.harmonics = s.harmonics;
  t.tone.filter = twill::FilterType(s.filter);
  t.tone.cutoff = s.cutoff;
  t.tone.resonance = s.resonance;
  t.tone.drive = s.drive;
  t.tone.amp_mode = 1;
  t.tone.attack = s.attack;
  t.tone.decay = s.decay;
  t.tone.sustain = s.sustain;
  t.tone.release = s.release;
  twill::Modulator& mod = t.mods[0];
  mod.type = twill::ModType::Lfo;
  mod.dest = twill::kParamDrive;
  mod.depth = s.lfo_depth;
  mod.shape = twill::LfoShape::Sine;
  mod.rate = s.lfo_rate;
  mod.retrigger = true;
  const twill::Tick length = 4 * twill::kTicksPerQuarter;
  twill::Clip& c = p.add_clip(0, length);
  twill::Note n;
  n.id = c.next_note_id++;
  n.start = 0;
  n.length = length;
  n.pitch = 60;
  n.velocity = 110;
  c.notes.push_back(n);
  t.arrangement.push_back(twill::Placement{0, c.id, 0, length});
  return p;
}

struct SteadyRun {
  std::vector<float> audio;
  int frames = 0;
  uint64_t digest = 0;
  uint64_t parameter = 0;
  uint64_t macro = 0;
  uint64_t filter = 0;
  uint64_t notes = 0;
};

SteadyRun run_steady_fixed(const SteadyScenarioSpec& spec) {
  twill::Project project = steady_fixed_project(spec);
  twill::Engine engine(8);
  engine.submit(twill::build_snapshot(project, 8, 1));
  engine.play();
  twill::perf::reset();
  constexpr int block = twill::Engine::kSubBlock;
  const int frames = spec.updates * block;
  SteadyRun run;
  run.frames = frames;
  run.audio.assign(size_t(frames) * 2, 0.0f);
  size_t ci = 0;
  for (int u = 0; u < spec.updates; ++u) {
    if (ci < spec.changes.size() && spec.changes[ci].first == u) {
      project.tracks[0].tone.cutoff = spec.changes[ci].second;
      engine.submit(twill::build_snapshot(project, 8, uint64_t(u) + 2));
      ++ci;
    }
    engine.render(&run.audio[size_t(u) * block * 2], block);
  }
  if (ci != spec.changes.size()) fail("steady-voices: a change update was not reached");
  run.digest = fnv1a(1469598103934665603ull, run.audio.data(), run.audio.size() * sizeof(float));
  run.parameter = twill::perf::read(twill::perf::kParameterSetupEvaluations);
  run.macro = twill::perf::read(twill::perf::kMacroParamEvaluations);
  run.filter = twill::perf::read(twill::perf::kFilterCoefficientEvaluations);
  return run;
}

float steady_curve(float low, float span, int mul, int offset, int mod, int tick) {
  int m = (tick * mul + offset) % mod;
  if (m < 0) m += mod;
  const float frac = float(m) / float(mod - 1);
  return std::max(0.0f, std::min(1.0f, low + span * frac));
}

SteadyRun run_steady_automated(const SteadyFixture& fixture) {
  const SteadyScenarioSpec& s = fixture.automated;
  twill::Project project;
  project.tempo = s.tempo;
  project.loop = false;
  project.tracks.resize(3);
  const double end_tick = double(s.updates) * double(s.tempo) / 250.0;
  const int lane_ticks = int(std::ceil(end_tick)) + 2;
  for (int ti = 0; ti < 3; ++ti) {
    const SteadyTrackSpec& tr = fixture.tracks[ti];
    twill::Track& t = project.tracks[size_t(ti)];
    t.instrument = twill::InstrumentType::Macro;
    t.voices = 1;
    t.level = 1;
    t.macro.engine = 8;
    t.macro.harmonics = tr.harmonics;
    t.tone.filter = twill::FilterType(tr.filter);
    t.tone.cutoff = steady_curve(s.cutoff_min, s.cutoff_span, s.cutoff_mul, tr.cutoff_offset, s.cutoff_mod, 0);
    t.tone.resonance = tr.resonance;
    t.tone.drive = tr.drive;
    t.tone.amp_mode = 1;
    t.tone.attack = s.attack;
    t.tone.decay = s.decay;
    t.tone.sustain = s.sustain;
    t.tone.release = s.release;
    const twill::Tick length = 4 * twill::kTicksPerQuarter;
    twill::Clip& c = project.add_clip(ti, length);
    twill::Lane cutoff;
    cutoff.param = twill::kParamCutoff;
    twill::Lane timbre;
    timbre.param = twill::kParamTimbre;
    for (int tick = 0; tick <= lane_ticks; ++tick) {
      cutoff.points.push_back({twill::Tick(tick),
                               steady_curve(s.cutoff_min, s.cutoff_span, s.cutoff_mul, tr.cutoff_offset,
                                            s.cutoff_mod, tick)});
      timbre.points.push_back({twill::Tick(tick),
                               steady_curve(s.timbre_min, s.timbre_span, s.timbre_mul, tr.timbre_offset,
                                            s.timbre_mod, tick)});
    }
    c.lanes.push_back(std::move(cutoff));
    c.lanes.push_back(std::move(timbre));
    for (const SteadyNoteSpec& ns : fixture.notes) {
      if (ns.track != ti) continue;
      for (int i = 0; i < ns.count; ++i) {
        twill::Note n;
        n.id = c.next_note_id++;
        n.start = twill::Tick(ns.start_tick + i * ns.period);
        n.length = twill::Tick(ns.length_ticks);
        n.pitch = uint8_t(ns.pitch);
        n.velocity = uint8_t(ns.velocity);
        c.notes.push_back(n);
      }
    }
    c.sort();
    t.arrangement.push_back(twill::Placement{0, c.id, 0, length});
  }
  twill::Engine engine(2);
  engine.submit(twill::build_snapshot(project, 8, 1));
  engine.play();
  twill::perf::reset();
  constexpr int block = twill::Engine::kSubBlock;
  const int frames = s.updates * block;
  SteadyRun run;
  run.frames = frames;
  run.audio.assign(size_t(frames) * 2, 0.0f);
  for (int u = 0; u < s.updates; ++u) engine.render(&run.audio[size_t(u) * block * 2], block);
  run.digest = fnv1a(1469598103934665603ull, run.audio.data(), run.audio.size() * sizeof(float));
  run.parameter = twill::perf::read(twill::perf::kParameterSetupEvaluations);
  run.macro = twill::perf::read(twill::perf::kMacroParamEvaluations);
  run.filter = twill::perf::read(twill::perf::kFilterCoefficientEvaluations);
  run.notes = twill::perf::read(twill::perf::kEngineNotesStarted);
  return run;
}

void steady_append_header(std::string& header, const char* name, const SteadyRun& run, int updates) {
  header += name;
  header += " updates=" + std::to_string(updates);
  header += " frames=" + std::to_string(run.frames);
  header += " digest=fnv1a64:" + hex64(run.digest) + "\n";
}

void run_steady_voices(const std::string& output_path, const std::string& tape_path,
                       const std::string& expected_path, const std::string& inject) {
  if (!inject.empty() && inject != "altered-sample" && inject != "excess-evaluation")
    fail("steady-voices: unknown injection %s", inject.c_str());
  const SteadyFixture fixture = read_steady_fixture(tape_path);
  SteadyRun constant = run_steady_fixed(fixture.constant);
  SteadyRun changed = run_steady_fixed(fixture.changed);
  SteadyRun automated = run_steady_automated(fixture);
  std::string header = "twill-perf/steady-voices/1\n";
  steady_append_header(header, "constant", constant, fixture.constant.updates);
  header += "changed updates=" + std::to_string(fixture.changed.updates) +
            " frames=" + std::to_string(changed.frames) + " digest=fnv1a64:" + hex64(changed.digest);
  for (const auto& c : fixture.changed.changes) {
    const size_t sample = size_t(c.first) * size_t(twill::Engine::kSubBlock) * 2;
    uint32_t left = 0, right = 0;
    std::memcpy(&left, &changed.audio[sample], sizeof left);
    std::memcpy(&right, &changed.audio[sample + 1], sizeof right);
    char bits[32];
    std::snprintf(bits, sizeof bits, "left=0x%08x right=0x%08x", left, right);
    header += " change_" + std::to_string(c.first) + "=" + bits;
  }
  header += "\n";
  steady_append_header(header, "automated", automated, fixture.automated.updates);
  header += "automated_notes=" + std::to_string(automated.notes) + "\n";
  if (inject == "altered-sample") {
    uint32_t bits = 0;
    std::memcpy(&bits, &constant.audio[0], sizeof bits);
    bits ^= 1u;
    std::memcpy(&constant.audio[0], &bits, sizeof bits);
  }
  uint64_t constant_filter = constant.filter;
  if (inject == "excess-evaluation") ++constant_filter;
  Output output(output_path);
  output.text(header);
  output.write(constant.audio.data(), constant.audio.size() * sizeof(float));
  output.write(changed.audio.data(), changed.audio.size() * sizeof(float));
  output.write(automated.audio.data(), automated.audio.size() * sizeof(float));
  output.close();
  bool expected_ok = false;
  const std::string expected = read_text(expected_path, expected_ok);
  if (!expected_ok) fail("steady-voices: the expected output %s is missing or unreadable", expected_path.c_str());
  if (inject != "altered-sample" && header != expected)
    fail("steady-voices: the output does not match the expected output");
  const std::vector<Count> counts = {
      {"constant_parameter_evaluations", constant.parameter},
      {"constant_macro_param_evaluations", constant.macro},
      {"constant_filter_evaluations", constant_filter},
      {"changed_parameter_evaluations", changed.parameter},
      {"changed_macro_param_evaluations", changed.macro},
      {"changed_filter_evaluations", changed.filter},
      {"automated_parameter_evaluations", automated.parameter},
      {"automated_macro_param_evaluations", automated.macro},
      {"automated_filter_evaluations", automated.filter},
      {"constant_updates", uint64_t(fixture.constant.updates)},
      {"changed_updates", uint64_t(fixture.changed.updates)},
      {"automated_updates", uint64_t(fixture.automated.updates)},
      {"automated_notes_started", automated.notes},
  };
  const std::vector<Unit> units = {
      {"constant_parameter_evaluations", "evaluation"},
      {"constant_macro_param_evaluations", "evaluation"},
      {"constant_filter_evaluations", "evaluation"},
      {"changed_parameter_evaluations", "evaluation"},
      {"changed_macro_param_evaluations", "evaluation"},
      {"changed_filter_evaluations", "evaluation"},
      {"automated_parameter_evaluations", "evaluation"},
      {"automated_macro_param_evaluations", "evaluation"},
      {"automated_filter_evaluations", "evaluation"},
      {"constant_updates", "update"},
      {"changed_updates", "update"},
      {"automated_updates", "update"},
      {"automated_notes_started", "note"},
  };
  print_measurement("steady-voices", units, counts, {}, output.bytes);
}

struct HelperLaneScene {
  std::vector<uint64_t> callbacks;
  int rate = 0, helpers = -1, loudest = 0;
  uint64_t frames = 0, wet_mix_dispatches = 0, effect_dispatches = 0;
};

struct HelperLaneRun {
  HelperLaneScene scenes[twill::perf_case::kHelperLaneSceneCount];
  std::vector<std::vector<float>> values;
  bool ended = false;
};

HelperLaneRun parse_helper_lanes(const std::string& text) {
  HelperLaneRun run;
  for (const std::string& line : split_lines(text)) {
    if (line.empty()) continue;
    if (run.ended) fail("helper-lanes: output after the end line: %s", line.c_str());
    int scene = -1, callback = -1;
    uint64_t digest = 0;
    HelperLaneScene total;
    if (line == "end") {
      run.ended = true;
    } else if (line.compare(0, 7, "values ") == 0) {
      std::vector<float>& values = run.values.emplace_back();
      for (size_t at = 7; at + 8 <= line.size(); at += 8)
        values.push_back(equiv_sample(uint32_t(std::strtoul(line.substr(at, 8).c_str(), nullptr, 16))));
    } else if (std::sscanf(line.c_str(), "callback %d %d %" SCNx64, &scene, &callback, &digest) == 3) {
      if (scene < 0 || scene >= twill::perf_case::kHelperLaneSceneCount ||
          callback != int(run.scenes[scene].callbacks.size()))
        fail("helper-lanes: unexpected guest line: %s", line.c_str());
      run.scenes[scene].callbacks.push_back(digest);
    } else if (std::sscanf(line.c_str(), "scene %d %d %d %" SCNu64 " %" SCNu64 " %" SCNu64 " %d", &scene, &total.rate,
                           &total.helpers, &total.frames, &total.wet_mix_dispatches, &total.effect_dispatches,
                           &total.loudest) == 7 &&
               scene >= 0 && scene < twill::perf_case::kHelperLaneSceneCount) {
      total.callbacks = std::move(run.scenes[scene].callbacks);
      run.scenes[scene] = std::move(total);
    } else {
      fail("helper-lanes: unexpected guest line: %s", line.c_str());
    }
  }
  return run;
}

void check_helper_lane_run(const HelperLaneRun& run, int rate, int helpers) {
  using namespace twill::perf_case;
  uint64_t frames = 0;
  for (int i = 0; i < kHelperLaneCallbacks; ++i) frames += uint64_t(kHelperLaneCallbackFrames[i % kHelperLaneCallbackSizes]);
  uint64_t wet_mix_dispatches = 0;
  for (int i = 0; i < kHelperLaneSceneCount; ++i) {
    const HelperLaneScene& scene = run.scenes[i];
    if (scene.callbacks.size() != size_t(kHelperLaneCallbacks) || scene.frames != frames)
      fail("helper-lanes: short run rate=%d helpers=%d scene=%s callbacks=%zu of %d", rate, helpers,
           kHelperLaneScenes[i], scene.callbacks.size(), kHelperLaneCallbacks);
    if (scene.rate != rate || scene.helpers != helpers)
      fail("helper-lanes: rate=%d helpers=%d scene=%s ran at rate %d with %d helpers", rate, helpers,
           kHelperLaneScenes[i], scene.rate, scene.helpers);
    if (scene.loudest < 100)
      fail("helper-lanes: silent run rate=%d helpers=%d scene=%s", rate, helpers, kHelperLaneScenes[i]);
    if ((scene.effect_dispatches > 0) != (helpers > 0))
      fail("helper-lanes: wrong effect path rate=%d helpers=%d scene=%s effect_dispatches=%llu", rate, helpers,
           kHelperLaneScenes[i], static_cast<unsigned long long>(scene.effect_dispatches));
    wet_mix_dispatches += scene.wet_mix_dispatches;
  }
  if ((wet_mix_dispatches > 0) != (helpers > 0))
    fail("helper-lanes: wrong wet mix path rate=%d helpers=%d wet_mix_dispatches=%llu", rate, helpers,
         static_cast<unsigned long long>(wet_mix_dispatches));
  if (run.values.size() != size_t(kHelperLaneCallbacks))
    fail("helper-lanes: missing values rate=%d helpers=%d callbacks=%zu", rate, helpers, run.values.size());
  if (!run.ended) fail("helper-lanes: no end line rate=%d helpers=%d", rate, helpers);
}

double helper_lane_difference(const std::vector<float>& a, const std::vector<float>& b) {
  if (a.size() != b.size()) return INFINITY;
  double worst = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    const double difference = std::fabs(double(a[i]) - double(b[i]));
    if (!(difference <= worst)) worst = std::isnan(difference) ? INFINITY : difference;
  }
  return worst;
}

void run_helper_lanes(const std::string& output_path, const std::string& guest_path, const std::string& inject) {
  using namespace twill::perf_case;
  if (!inject.empty() && inject != "altered-callback" && inject != "altered-value" && inject != "missing-callback" &&
      inject != "empty-run" && inject != "serial-render")
    fail("helper-lanes: unknown injection %s", inject.c_str());
  if (guest_path.empty()) infra("helper-lanes: no guest directory was given");
  const std::string elf = guest_path + "/helper_lanes";
  constexpr double kLargestDifference = 6e-5;
  constexpr int kGridByGridScene = 2;
  std::string text = "twill-perf/helper-lanes/1\n";
  uint64_t compared = 0, frames = 0, wet_mix_dispatches = 0, effect_dispatches = 0;
  for (const int rate : kHelperLaneRates) {
    HelperLaneRun serial, single;
    for (int helpers = 0; helpers <= kHelperLaneMaxHelpers; ++helpers) {
      const bool planted = helpers == kHelperLaneMaxHelpers;
      std::string guest_text = run_guest("helper-lanes", elf, {"qemu-arm", "-cpu", "cortex-a15", elf, std::to_string(rate),
                                         std::to_string(helpers), planted && inject == "serial-render" ? "0" : "1"});
      if (planted && inject == "empty-run") guest_text.clear();
      HelperLaneRun run = parse_helper_lanes(guest_text);
      if (planted && inject == "missing-callback") run.scenes[kHelperLaneSceneCount - 1].callbacks.pop_back();
      if (planted && inject == "altered-callback") run.scenes[kHelperLaneSceneCount - 1].callbacks.back() ^= 1u;
      if (planted && inject == "altered-value") run.values.back().back() += 0.01f;
      check_helper_lane_run(run, rate, helpers);
      for (int i = 0; i < kHelperLaneSceneCount; ++i) {
        const HelperLaneScene& scene = run.scenes[i];
        if (helpers > 0) {
          for (int callback = 0; callback < kHelperLaneCallbacks; ++callback, ++compared) {
            const size_t at = size_t(callback);
            if (i == kGridByGridScene) {
              const double worst = helper_lane_difference(run.values[at], serial.values[at]);
              if (!(worst <= kLargestDifference))
                fail("helper-lanes: difference %.1e rate=%d helpers=%d scene=%s callback=%d", worst, rate, helpers,
                     kHelperLaneScenes[i], callback);
            }
            const HelperLaneRun& exact = i == kGridByGridScene && helpers > 1 ? single : serial;
            if ((i != kGridByGridScene || helpers > 1) && scene.callbacks[at] != exact.scenes[i].callbacks[at])
              fail("helper-lanes: mismatch rate=%d helpers=%d scene=%s callback=%d", rate, helpers, kHelperLaneScenes[i],
                   callback);
          }
        }
        frames += scene.frames;
        wet_mix_dispatches += scene.wet_mix_dispatches;
        effect_dispatches += scene.effect_dispatches;
        text += "rate=" + std::to_string(rate) + " helpers=" + std::to_string(helpers) + " scene=" +
                kHelperLaneScenes[i] + " callbacks=" + std::to_string(scene.callbacks.size()) +
                " wet_mix_dispatches=" + std::to_string(scene.wet_mix_dispatches) +
                " effect_dispatches=" + std::to_string(scene.effect_dispatches) + "\n";
      }
      if (helpers == 0) serial = std::move(run);
      else if (helpers == 1) single = std::move(run);
    }
  }
  Output output(output_path);
  output.text(text);
  output.close();
  const std::vector<Count> counts = {
      {"compared_callbacks", compared},
      {"rendered_frames", frames},
      {"wet_mix_dispatches", wet_mix_dispatches},
      {"effect_dispatches", effect_dispatches},
  };
  const std::vector<Unit> units = {
      {"compared_callbacks", "audio_callback"},
      {"rendered_frames", "frame"},
      {"wet_mix_dispatches", "dispatch"},
      {"effect_dispatches", "dispatch"},
  };
  print_measurement("helper-lanes", units, counts, {}, output.bytes);
}

void run_chord_wake(const std::string& output_path, const std::string& guest_path, const std::string& inject) {
  constexpr uint64_t kWakes = 144;
  constexpr double kLoudestDifference = 0.03;
  constexpr double kQuietestPeak = 0.1;
  if (!inject.empty() && inject != "click" && inject != "empty-run")
    fail("chord-wake: unknown injection %s", inject.c_str());
  if (guest_path.empty()) infra("chord-wake: no guest directory was given");
  const std::string elf = guest_path + "/chord_wake";
  std::string guest_text =
      run_guest("chord-wake", elf, {"qemu-arm", "-cpu", "cortex-a15", elf, inject == "click" ? "click" : "clean"});
  if (inject == "empty-run") guest_text.clear();
  std::string text = "twill-perf/chord-wake/1\n";
  uint64_t wakes = 0, compared = 0;
  bool ended = false;
  for (const std::string& line : split_lines(guest_text)) {
    if (line.empty()) continue;
    if (ended) fail("chord-wake: output after the end line: %s", line.c_str());
    if (line == "end") {
      ended = true;
      continue;
    }
    char change[32] = {};
    int note = 0, held = 0, frames = 0;
    double peak = 0, before = 0, after = 0;
    if (std::sscanf(line.c_str(), "wake %31s %d %d %d %lf %lf %lf", change, &note, &held, &frames, &peak, &before,
                    &after) != 7)
      fail("chord-wake: unexpected guest line: %s", line.c_str());
    if (!(peak > kQuietestPeak)) fail("chord-wake: silent run change=%s note=%d held=%d", change, note, held);
    if (!(before <= kLoudestDifference * peak))
      fail("chord-wake: held sound differs change=%s note=%d held=%d", change, note, held);
    if (!(after <= kLoudestDifference * peak)) fail("chord-wake: click change=%s note=%d held=%d", change, note, held);
    ++wakes;
    compared += uint64_t(frames);
    text += "change=" + std::string(change) + " note=" + std::to_string(note) + " held=" + std::to_string(held) +
            " frames=" + std::to_string(frames) + "\n";
  }
  if (wakes != kWakes)
    fail("chord-wake: %llu wakes expected, %llu ran", static_cast<unsigned long long>(kWakes),
         static_cast<unsigned long long>(wakes));
  if (!ended) fail("chord-wake: no end line");
  Output output(output_path);
  output.text(text);
  output.close();
  const std::vector<Count> counts = {{"chord_wakes", wakes}, {"compared_frames", compared}};
  const std::vector<Unit> units = {{"chord_wakes", "wake"}, {"compared_frames", "frame"}};
  print_measurement("chord-wake", units, counts, {}, output.bytes);
}

struct KernelBound {
  const char* scene;
  double rms, peak;
};

constexpr KernelBound kKernelBounds[] = {
    {"reverb-clean", 6e-7, 6e-7},         {"reverb-lofi", 8e-3, 8e-3},
    {"compressor-audio", 2e-7, 8e-7},     {"compressor-reduction", 1e-7, 3e-7},
    {"additive", 1.2e-3, 3.5e-3},         {"modal", 1e-4, 1.5e-4},
    {"shaped-wavetable", 1e-3, 1e-3},     {"shaped-pluck", 4.5e-3, 2e-3},
    {"shaped-analog", 2.5e-3, 1.2e-2},    {"shaped-strings", 1.5e-3, 1e-3},
    {"moving-tone", 2e-4, 5e-4},          {"sleeping-group", 0.25, 0.45},
    {"mixed-tone", 8e-4, 5e-4},           {"mixed-filters", 1.2e-3, 8e-4},
    {"metal-bach", 6e-3, 1e-2},           {"swarm", 3e-5, 6.5e-5},
    {"virtual-analog", 2.5e-3, 3.5e-2},
};
constexpr size_t kKernelSceneCount = std::size(kKernelBounds);

std::vector<std::vector<float>> kernel_scenes(const std::string& text, int rate, const char* build) {
  std::vector<std::vector<float>> scenes;
  size_t at = text.find("scene ");
  for (const KernelBound& bound : kKernelBounds) {
    char name[32] = {};
    size_t samples = 0;
    const size_t line = at == std::string::npos ? at : text.find('\n', at);
    if (line == std::string::npos ||
        std::sscanf(text.substr(at, line - at).c_str(), "scene %31s %zu", name, &samples) != 2 ||
        std::strcmp(name, bound.scene) != 0 || samples == 0 ||
        samples > (text.size() - line - 1) / sizeof(float))
      fail("kernel-bounds: missing scene rate=%d build=%s scene=%s", rate, build, bound.scene);
    std::vector<float> scene(samples);
    std::memcpy(scene.data(), text.data() + line + 1, samples * sizeof(float));
    scenes.push_back(std::move(scene));
    at = line + 1 + samples * sizeof(float);
  }
  if (text.compare(at, std::string::npos, "end\n") != 0)
    fail("kernel-bounds: no end line rate=%d build=%s", rate, build);
  return scenes;
}

void run_kernel_bounds(const std::string& output_path, const std::string& guest_path, const std::string& inject) {
  if (!inject.empty() && inject != "altered-sample" && inject != "scalar-twice" && inject != "empty-run")
    fail("kernel-bounds: unknown injection %s", inject.c_str());
  if (guest_path.empty()) infra("kernel-bounds: no guest directory was given");
  constexpr double kQuietestPeak = 0.1;
  std::string text = "twill-perf/kernel-bounds/1\n";
  uint64_t compared_scenes = 0, compared_samples = 0;
  for (const int rate : {24000, 32000, 48000}) {
    const auto render = [&](const char* build) {
      const std::string elf = guest_path + "/" + build + "/kernel_bounds";
      return run_guest("kernel-bounds", elf, {"qemu-arm", "-cpu", "cortex-a15", elf, std::to_string(rate)});
    };
    const std::string vector_text =
        inject == "empty-run" ? "" : render(inject == "scalar-twice" ? "scalar" : "vector");
    const auto scalar = kernel_scenes(render("scalar"), rate, "scalar");
    auto vector = kernel_scenes(vector_text, rate, "vector");
    if (inject == "altered-sample" && rate == 48000) vector.back().back() += 0.01f;
    for (size_t scene = 0; scene < kKernelSceneCount; ++scene) {
      const KernelBound& bound = kKernelBounds[scene];
      const std::vector<float>&expected = scalar[scene], &actual = vector[scene];
      if (expected.size() != actual.size())
        fail("kernel-bounds: different lengths rate=%d scene=%s", rate, bound.scene);
      double peak = 0, power = 0, worst = 0, error_power = 0;
      for (size_t i = 0; i < expected.size(); ++i) {
        const double error = double(actual[i]) - double(expected[i]);
        if (!std::isfinite(error)) fail("kernel-bounds: not a number rate=%d scene=%s", rate, bound.scene);
        peak = std::max(peak, std::fabs(double(expected[i])));
        worst = std::max(worst, std::fabs(error));
        power += double(expected[i]) * double(expected[i]);
        error_power += error * error;
      }
      if (!(peak > kQuietestPeak)) fail("kernel-bounds: silent run rate=%d scene=%s", rate, bound.scene);
      if (worst == 0)
        fail("kernel-bounds: no difference between the builds rate=%d scene=%s", rate, bound.scene);
      if (!(worst <= bound.peak * peak))
        fail("kernel-bounds: peak error above the bound rate=%d scene=%s", rate, bound.scene);
      if (!(error_power <= bound.rms * bound.rms * power))
        fail("kernel-bounds: rms error above the bound rate=%d scene=%s", rate, bound.scene);
      ++compared_scenes;
      compared_samples += expected.size();
      text += "rate=" + std::to_string(rate) + " scene=" + bound.scene +
              " samples=" + std::to_string(expected.size()) + "\n";
    }
  }
  Output output(output_path);
  output.text(text);
  output.close();
  const std::vector<Count> counts = {{"compared_scenes", compared_scenes}, {"compared_samples", compared_samples}};
  const std::vector<Unit> units = {{"compared_scenes", "scene"}, {"compared_samples", "sample"}};
  print_measurement("kernel-bounds", units, counts, {}, output.bytes);
}

int usage() {
  std::fprintf(stderr,
               "usage: twill_perf <editor|queue|audio-kernel|render-trace|dispatch|pluck|pluck-master|pluck-song|"
               "subdivision|pad|chords|chords-demo|sampler-mix|realtime-audio|audio-equivalence|helper-lanes|chord-wake|kernel-bounds|steady-voices> "
               "--output PATH [--tape PATH] [--demo PATH] [--project PATH] [--pcm PATH] [--fixture PATH] [--guest PATH] "
               "[--expected PATH] [--inject NAME]\n");
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) return usage();
  const std::string name = argv[1];
  std::string output, tape, demo, project_path, pcm, fixture, guest, expected, inject;
  for (int i = 2; i < argc; ++i) {
    const std::string arg = argv[i];
    auto value = [&](std::string& out) {
      if (i + 1 >= argc) fail("missing value for %s", arg.c_str());
      out = argv[++i];
    };
    if (arg == "--output") value(output);
    else if (arg == "--tape") value(tape);
    else if (arg == "--demo") value(demo);
    else if (arg == "--project") value(project_path);
    else if (arg == "--pcm") value(pcm);
    else if (arg == "--fixture") value(fixture);
    else if (arg == "--guest") value(guest);
    else if (arg == "--expected") value(expected);
    else if (arg == "--inject") value(inject);
    else return usage();
  }
  if (output.empty()) return usage();

  if (name == "editor") run_editor(output, inject);
  else if (name == "queue") run_queue(output, tape, project_path, inject);
  else if (name == "render-trace") run_render_trace(output, tape, expected, inject);
  else if (name == "dispatch") run_dispatch(output, tape, demo, expected, inject);
  else if (name == "subdivision") run_subdivision(output, tape, expected, inject);
  else if (name == "audio-kernel") run_audio_kernel(output, pcm, guest, inject);
  else if (name == "pluck") run_pluck(output, tape, expected, guest, inject);
  else if (name == "pad") run_pad(output, guest);
  else if (name == "chords") run_chords(output, guest, expected, inject);
  else if (name == "sampler-mix") run_sampler_mix(output, guest, expected, inject);
  else if (name == "chords-demo") run_chords_demo(output, expected, inject);
  else if (name == "pluck-master") run_pluck_master(output, expected, inject);
  else if (name == "pluck-song") run_pluck_song(output, project_path, expected, inject);
  else if (name == "realtime-audio") run_realtime_audio(output, tape, expected, inject);
  else if (name == "audio-equivalence")
    run_audio_equivalence(output, fixture, expected, guest, inject);
  else if (name == "helper-lanes") run_helper_lanes(output, guest, inject);
  else if (name == "chord-wake") run_chord_wake(output, guest, inject);
  else if (name == "kernel-bounds") run_kernel_bounds(output, guest, inject);
  else if (name == "steady-voices") run_steady_voices(output, tape, expected, inject);
  else return usage();
  return 0;
}
