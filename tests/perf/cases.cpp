#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <spawn.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "PluckTape.h"

#include "app/App.h"
#include "app/DemoSong.h"
#include "engine/Dispatch.h"
#include "engine/Engine.h"
#include "engine/PluckBatch.h"
#include "engine/SamplerRun.h"
#include "engine/Snapshot.h"
#include "gfx/Canvas.h"
#include "model/ProjectFile.h"
#include "perf/Counters.h"
#include "perf/DispatchCapture.h"
#include "perf/RenderTrace.h"
#include "platform/null/NullPlatform.h"

#include "params.h"

extern char** environ;

namespace {

using twill::perf_case::kAudioChannels;
using twill::perf_case::kAudioFrames;
using twill::perf_case::kAudioInc;
using twill::perf_case::kAudioPos;
using twill::perf_case::kQueueBlock;
using twill::perf_case::kSeed;

[[noreturn]] void fail(const char* format, ...) {
  std::fprintf(stderr, "twill_perf: ");
  va_list args;
  va_start(args, format);
  std::vfprintf(stderr, format, args);
  va_end(args);
  std::fprintf(stderr, "\n");
  std::exit(1);
}

[[noreturn]] void infra(const char* format, ...) {
  std::fprintf(stderr, "twill_perf infrastructure: ");
  va_list args;
  va_start(args, format);
  std::vfprintf(stderr, format, args);
  va_end(args);
  std::fprintf(stderr, "\n");
  std::exit(2);
}

uint64_t fnv1a(uint64_t hash, const void* data, size_t size) {
  const auto* bytes = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < size; ++i) {
    hash ^= bytes[i];
    hash *= 1099511628211ull;
  }
  return hash;
}

std::string hex64(uint64_t value) {
  char text[17];
  std::snprintf(text, sizeof text, "%016" PRIx64, value);
  return text;
}

std::string hex_digest(const void* data, size_t size) { return "fnv1a64:" + hex64(fnv1a(1469598103934665603ull, data, size)); }

bool read_file(const std::string& path, std::vector<uint8_t>& out) {
  FILE* file = std::fopen(path.c_str(), "rb");
  if (!file) return false;
  out.clear();
  uint8_t buffer[65536];
  size_t got;
  while ((got = std::fread(buffer, 1, sizeof buffer, file)) > 0) out.insert(out.end(), buffer, buffer + got);
  const bool ok = std::ferror(file) == 0;
  std::fclose(file);
  return ok;
}

std::string read_text(const std::string& path, bool& ok) {
  std::vector<uint8_t> bytes;
  ok = read_file(path, bytes);
  return std::string(bytes.begin(), bytes.end());
}

struct Output {
  FILE* file = nullptr;
  uint64_t bytes = 0;

  explicit Output(const std::string& path) : file(std::fopen(path.c_str(), "wb")) {
    if (!file) infra("cannot write %s: %s", path.c_str(), std::strerror(errno));
  }
  ~Output() {
    if (file) std::fclose(file);
  }
  Output(const Output&) = delete;
  Output& operator=(const Output&) = delete;

  void write(const void* data, size_t size) {
    if (size && std::fwrite(data, 1, size, file) != size) infra("short write: %s", std::strerror(errno));
    bytes += size;
  }
  void text(const std::string& value) { write(value.data(), value.size()); }
  void u32(uint32_t value) { write(&value, sizeof value); }
  void close() {
    if (!file) return;
    const bool ok = std::fclose(file) == 0;
    file = nullptr;
    if (!ok) infra("short write: %s", std::strerror(errno));
  }
};

struct Unit {
  std::string name;
  std::string unit;
};

struct Count {
  std::string name;
  uint64_t value;
};

struct Input {
  const char* name;
  std::string digest;
};

void print_measurement(const char* name, const std::vector<Unit>& units, const std::vector<Count>& counts,
                       const std::vector<Input>& inputs, uint64_t output_bytes) {
  std::printf("{\"case\":\"%s\",\"seed\":%d,\"units\":{", name, kSeed);
  for (size_t i = 0; i < units.size(); ++i)
    std::printf("%s\"%s\":\"%s\"", i ? "," : "", units[i].name.c_str(), units[i].unit.c_str());
  std::printf("},\"counters\":{");
  for (size_t i = 0; i < counts.size(); ++i)
    std::printf("%s\"%s\":%" PRIu64, i ? "," : "", counts[i].name.c_str(), counts[i].value);
  std::printf("},\"inputs\":{");
  for (size_t i = 0; i < inputs.size(); ++i)
    std::printf("%s\"%s\":\"%s\"", i ? "," : "", inputs[i].name, inputs[i].digest.c_str());
  std::printf("},\"output_bytes\":%" PRIu64 "}\n", output_bytes);
}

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

std::vector<uint8_t> read_pcm(const std::string& path) {
  std::vector<uint8_t> bytes;
  if (!read_file(path, bytes)) fail("audio-kernel: the PCM %s is missing or unreadable", path.c_str());
  if (bytes.size() % (2 * size_t(kAudioChannels)) != 0) fail("audio-kernel: the PCM size is not stereo frames");
  return bytes;
}

struct GuestManifest {
  std::string elf;
  std::string engine_elf;
  std::string plugin;
  uint64_t start = 0;
  uint64_t end = 0;
  uint64_t stop = 0;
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
    else if (key == "stop") manifest.stop = std::strtoull(value.c_str(), nullptr, 0);
  }
  if (manifest.elf.empty() || manifest.plugin.empty() || manifest.end <= manifest.start)
    infra("audio-kernel: the guest manifest %s is incomplete", path.c_str());
  return manifest;
}

uint64_t run_guest(const std::string& manifest_path, std::string& digest_out, std::string* full_output = nullptr,
                    bool allow_missing_digest = false) {
  const GuestManifest manifest = read_manifest(manifest_path);
  const std::string stdout_path = manifest_path + ".guest-out";
  const std::string stderr_path = manifest_path + ".guest-err";
  const std::string count_path = manifest_path + ".guest-count";
  const std::string plugin_arg = manifest.plugin + ",start=0x" + hex64(manifest.start) + ",end=0x" +
                                 hex64(manifest.end) + ",stop=0x" + hex64(manifest.stop) + ",out=" + count_path;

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
      inject != "over-limit-scalar-grids")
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
      v.note_on();
      st.started = e.started;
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
          v.note_off();
        }
      } else {
        st.quiet = peak < twill::kQuietLevel ? st.quiet + 1 : 0;
        if (st.quiet > twill::kQuietBlocksToFree || grid_clock - st.started > twill::kMaxRingSamples)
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
  uint64_t reported_scalar = guest_scalar;
  if (inject == "over-limit-scalar-grids") reported_scalar = 34005;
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

int usage() {
  std::fprintf(stderr,
               "usage: twill_perf <editor|queue|audio-kernel|render-trace|dispatch|pluck|pluck-master> --output PATH "
               "[--tape PATH] [--demo PATH] [--project PATH] [--pcm PATH] [--guest PATH] [--expected PATH] [--inject NAME]\n");
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) return usage();
  const std::string name = argv[1];
  std::string output, tape, demo, project_path, pcm, guest, expected, inject;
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
  else if (name == "audio-kernel") run_audio_kernel(output, pcm, guest, inject);
  else if (name == "pluck") run_pluck(output, tape, expected, guest, inject);
  else if (name == "pad") run_pad(output, guest);
  else if (name == "pluck-master") run_pluck_master(output, expected, inject);
  else return usage();
  return 0;
}
