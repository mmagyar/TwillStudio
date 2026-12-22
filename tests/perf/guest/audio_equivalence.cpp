#include <cstddef>
#include <cstdint>
#include <new>

#include "../AudioEquivTape.h"
#include "engine/Engine.h"
#include "engine/Sample.h"
#include "engine/Snapshot.h"
#include "model/Project.h"
#include "perf/Counters.h"

extern "C" void semihost_write0(const char* text);
extern "C" const unsigned char perf_equiv_start[];
extern "C" const unsigned char perf_equiv_end[];

namespace {

using namespace twill::perf_case;

constexpr int kMaxFrames = kAudioEquivMainFrames + kAudioEquivContinuationFrames;
alignas(16) float g_output[2 * kMaxFrames];
char g_chunk[2049];
int g_chunk_pos = 0;

void flush_text() {
  if (!g_chunk_pos) return;
  g_chunk[g_chunk_pos] = 0;
  semihost_write0(g_chunk);
  g_chunk_pos = 0;
}

void put_char(char c) {
  if (g_chunk_pos == 2048) flush_text();
  g_chunk[g_chunk_pos++] = c;
}

void put_str(const char* s) {
  for (; *s; ++s) put_char(*s);
}

void put_uint(uint64_t v) {
  char digits[24];
  int n = 0;
  do {
    digits[n++] = char('0' + v % 10);
    v /= 10;
  } while (v);
  while (n--) put_char(digits[n]);
}

void put_hex(uint64_t v, int digits) {
  const char* hex = "0123456789abcdef";
  for (int i = digits - 1; i >= 0; --i) put_char(hex[(v >> (i * 4)) & 15]);
}

void put_key(const char* key, uint64_t value) {
  put_char(' ');
  put_str(key);
  put_char('=');
  put_uint(value);
}

twill::SampleData g_sample;

void build_sample(uint32_t seed) {
  g_sample.frames = 512;
  g_sample.source_rate = 48000;
  g_sample.source_channels = 2;
  g_sample.channels = 2;
  g_sample.loop_start = -1;
  g_sample.loop_end = -1;
  g_sample.onsets.clear();
  g_sample.pcm.resize(size_t(g_sample.frames) * 2);
  for (int i = 0; i < g_sample.frames; ++i) {
    const int p0 = int((uint32_t(i) * 97u + seed * 13u) & 4095u);
    const int p1 = int((uint32_t(i) * 53u + seed * 29u) & 2047u);
    const int a0 = p0 < 2048 ? p0 - 1024 : 3072 - p0;
    const int a1 = p1 - 1024;
    g_sample.pcm[size_t(2 * i)] = int16_t(a0 * 16);
    g_sample.pcm[size_t(2 * i + 1)] = int16_t(a1 * 15);
  }
}

std::unique_ptr<twill::Snapshot> make_snapshot(const twill::Project& project, const AudioEquivFixture& f,
                                               uint64_t revision) {
  std::unique_ptr<twill::Snapshot> snapshot = twill::build_snapshot(project, twill::kMaxTracks, revision);
  if (f.instrument == 1) snapshot->tracks[0].sample = &g_sample;
  return snapshot;
}

void make_project(const AudioEquivFixture& f, twill::Project& project) {
  project.tempo = 120;
  project.loop = false;
  project.tracks.emplace_back();
  twill::Track& track = project.tracks.back();
  track.instrument = f.instrument == 1 ? twill::InstrumentType::Sampler : twill::InstrumentType::Macro;
  track.voices = f.voices;
  track.macro.engine = f.engine;
  track.macro.harmonics = f.harmonics;
  track.macro.timbre = f.timbre;
  track.macro.morph = f.morph;
  track.macro.decay = f.decay;
  track.macro.lpg_colour = f.lpg_colour;
  track.macro.output = twill::MacroOutput::Main;
  track.level = f.level;
  track.pan = f.pan_start;
  if (track.instrument == twill::InstrumentType::Sampler) {
    track.sampler.mode = twill::SamplerMode::Single;
    track.sampler.root = 60;
    track.sampler.start = 0;
    track.sampler.end = 1;
    track.sampler.loop = twill::LoopMode::Forward;
    track.sampler.loop_start = f.loop_start;
    track.sampler.loop_end = f.loop_end;
  }
  if (f.pan_lane) {
    project.clips.emplace_back();
    twill::Clip& clip = project.clips.back();
    clip.id = project.next_clip_id++;
    clip.track = 0;
    clip.length = 4 * twill::kTicksPerQuarter;
    twill::Lane lane;
    lane.param = twill::kParamPan;
    lane.set_point(0, -1.0f);
    lane.set_point(twill::Tick(f.pan_lane_ticks / 2), 1.0f);
    lane.set_point(twill::Tick(f.pan_lane_ticks), -1.0f);
    clip.lanes.push_back(lane);
    project.tracks[0].arrangement.push_back({0, clip.id, 0, clip.length});
  }
}

void start_notes(twill::Engine& engine, const AudioEquivFixture& f) {
  if (f.kind == kAudioEquivChords) {
    for (int pitch : {48, 55, 60, 67}) engine.live_note(0, uint8_t(pitch), 105);
    return;
  }
  engine.live_note(0, uint8_t(int(f.note + 0.5f)), 105);
}

void stop_notes(twill::Engine& engine, const AudioEquivFixture& f) {
  if (f.kind == kAudioEquivChords) {
    for (int pitch : {48, 55, 60, 67}) engine.live_note(0, uint8_t(pitch), 0);
    return;
  }
  engine.live_note(0, uint8_t(int(f.note + 0.5f)), 0);
}

uint64_t hash_output() {
  const auto* bytes = reinterpret_cast<const uint8_t*>(g_output);
  const size_t size = size_t(2 * kMaxFrames) * sizeof(float);
  uint64_t hash = 1469598103934665603ull;
  for (size_t i = 0; i < size; ++i) hash = (hash ^ bytes[i]) * 1099511628211ull;
  return hash;
}

bool render_fixture(const AudioEquivFixture& f, uint32_t index) {
  if (f.kind < kAudioEquivPluck || f.kind > kAudioEquivReleaseTail) return false;
  if (f.main_frames != kAudioEquivMainFrames || f.continuation_frames != kAudioEquivContinuationFrames) return false;
  for (int i = 0; i < 3; ++i) {
    if (f.frame_spans[i] != i + 3 || f.grid_spans[i] != i + 3) return false;
  }
  if (f.full_grid_frames < 0 || f.full_grid_frames > f.main_frames || f.full_grid_frames % 12 != 0)
    return false;
  if (f.pan_lane_ticks <= 0) return false;

  if (f.instrument == 1) build_sample(f.seed);
  twill::Project project;
  make_project(f, project);
  twill::Engine engine(8, 0, EQUIV_SAMPLE_RATE);
  engine.start_workers(0, nullptr, nullptr, true);
  engine.submit(make_snapshot(project, f, 1));
  if (f.kind == kAudioEquivPanRamp) {
    engine.locate(0);
    engine.play();
  }
  start_notes(engine, f);

  uint64_t span_frames[3] = {};
  uint64_t span_grids[3] = {};
  int offset = 0;
  auto render_call = [&](int frames) {
    engine.render(g_output + 2 * offset, frames);
    offset += frames;
  };
  twill::perf::reset();

  int grid_cycle = 0;
  while (offset < f.full_grid_frames) {
    const int grids = f.grid_spans[grid_cycle++ % 3];
    const int frames = grids * 12;
    if (!(frames > 0) || offset + frames > f.full_grid_frames) return false;
    render_call(frames);
    if (grids >= 3 && grids <= 5) ++span_grids[grids - 3];
  }

  auto render_small = [&](int until, int& cycle) {
    while (offset < until) {
      int frames = f.frame_spans[cycle++ % 3];
      if (frames > until - offset) frames = until - offset;
      if (frames <= 0) return false;
      render_call(frames);
      if (frames >= 3 && frames <= 5) ++span_frames[frames - 3];
    }
    return offset == until;
  };
  int small_cycle = 0;
  if (!render_small(f.main_frames, small_cycle)) return false;

  if (f.state_transition == 0) {
    stop_notes(engine, f);
  } else if (f.state_transition == 1) {
    project.tracks[0].pan = f.transition_pan;
    engine.submit(make_snapshot(project, f, 2));
  } else if (f.state_transition == 2) {
    project.tracks[0].macro.harmonics = f.transition_harmonics;
    project.tracks[0].macro.morph = f.transition_morph;
    engine.submit(make_snapshot(project, f, 2));
  } else {
    return false;
  }

  small_cycle = 0;
  if (!render_small(f.main_frames + f.continuation_frames, small_cycle)) return false;
  if (offset != kMaxFrames) return false;

  const uint64_t pluck_grouped = twill::perf::read(twill::perf::kPluckGroupedGrids);
  const uint64_t pad_frames = twill::perf::read(twill::perf::kVectorPadFrames);
  const uint64_t wavetable_blocks = twill::perf::read(twill::perf::kVectorWavetableVoiceBlocks);
  const uint64_t sampler_frames = twill::perf::read(twill::perf::kVectorSamplerFrames);
  const uint64_t pan_frames = twill::perf::read(twill::perf::kVectorPanFrames);
  const uint64_t scale_frames = twill::perf::read(twill::perf::kVectorScaleFrames);
  const uint64_t scalar_tails = twill::perf::read(twill::perf::kScalarTailFrames);
  const uint64_t digest = hash_output();

  put_str("EQUIV_FIXTURE");
  put_key("index", index);
  put_key("kind", uint64_t(f.kind));
  put_str(" name=");
  put_str(audio_equiv_fixture_name(f.kind));
  put_key("frames", uint64_t(kMaxFrames));
  put_key("main_frames", uint64_t(f.main_frames));
  put_key("continuation_frames", uint64_t(f.continuation_frames));
  put_key("channel_samples", uint64_t(kMaxFrames * 2));
  put_key("spans_frames_3", span_frames[0]);
  put_key("spans_frames_4", span_frames[1]);
  put_key("spans_frames_5", span_frames[2]);
  put_key("spans_grids_3", span_grids[0]);
  put_key("spans_grids_4", span_grids[1]);
  put_key("spans_grids_5", span_grids[2]);
  put_key("pluck_grouped", pluck_grouped);
  put_key("pad_frames", pad_frames);
  put_key("wavetable_voice_blocks", wavetable_blocks);
  put_key("sampler_frames", sampler_frames);
  put_key("pan_frames", pan_frames);
  put_key("scale_frames", scale_frames);
  put_key("scalar_tail_frames", scalar_tails);
  put_str(" digest=fnv1a64:");
  put_hex(digest, 16);
  put_char('\n');

  put_str("EQUIV_SAMPLES ");
  for (int i = 0; i < 2 * kMaxFrames; ++i) {
    uint32_t bits;
    union {
      float f;
      uint32_t u;
    } v;
    v.f = g_output[i];
    bits = v.u;
    put_hex(bits, 8);
  }
  put_char('\n');
  return true;
}

}  // namespace

extern "C" int guest_main() {
  const unsigned char* data = perf_equiv_start;
  const size_t bytes = size_t(perf_equiv_end - perf_equiv_start);
  uint32_t count = 0;
  if (!audio_equiv_tape_ok(data, bytes, count)) {
    put_str("equiv_error=tape\n");
    flush_text();
    return 1;
  }
  for (uint32_t i = 0; i < count; ++i) {
    AudioEquivFixture fixture;
    read_audio_equiv_fixture(data, i, fixture);
    if (!render_fixture(fixture, i)) {
      put_str("equiv_error=fixture\n");
      flush_text();
      return 1;
    }
  }
  flush_text();
  return 0;
}
