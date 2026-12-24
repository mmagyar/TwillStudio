#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

#include "engine/Effects.h"
#include "engine/Engine.h"
#include "engine/Snapshot.h"
#include "model/Project.h"
#include "../../MetalBachSong.h"

namespace {

using namespace twill;

constexpr int kMostFrames = 240;
constexpr int kStereoStride = 5;

void emit(const char* scene, const std::vector<float>& samples) {
  std::printf("scene %s %zu\n", scene, samples.size());
  std::fwrite(samples.data(), sizeof(float), samples.size(), stdout);
}

struct Noise {
  uint32_t state = 1;
  float next() {
    state = state * 1664525u + 1013904223u;
    return float(int32_t(state)) / 2147483648.0f;
  }
};

void voices(const char* scene, int model, int rate) {
  struct Setting {
    float harmonics, timbre, morph;
  };
  constexpr Setting kSettings[] = {{0.5f, 0.5f, 0.5f}, {0.2f, 0.3f, 0.75f}, {0.75f, 0.7f, 0.2f}, {0.3f, 0.95f, 0.0f}};
  std::vector<float> samples;
  float out[2 * kMostFrames];
  for (const Setting& setting : kSettings) {
    for (const int pitch : {36, 57, 79}) {
      Project project;
      project.loop = false;
      Track track;
      track.instrument = InstrumentType::Macro;
      track.voices = 2;
      track.level = 0.5f;
      track.macro.engine = model;
      track.macro.harmonics = setting.harmonics;
      track.macro.timbre = setting.timbre;
      track.macro.morph = setting.morph;
      track.macro.decay = 0.75f;
      project.tracks.push_back(track);
      Engine engine(2, 0, rate);
      engine.start_workers(0, nullptr, nullptr, true);
      engine.submit(build_snapshot(project, kMaxTracks, 1));
      engine.render(out, kMostFrames);
      engine.live_note(0, uint8_t(pitch), 105);
      const int blocks = rate / 4 / kMostFrames;
      for (int block = 0; block < blocks; ++block) {
        if (block == blocks * 3 / 4) engine.live_note(0, uint8_t(pitch), 0);
        engine.render(out, kMostFrames);
        for (int i = 0; i < kMostFrames; ++i) samples.push_back(out[2 * i]);
      }
    }
  }
  emit(scene, samples);
}

void shaped(const char* scene, int model, int rate) {
  struct Shape {
    FilterType filter;
    float cutoff, resonance, drive;
  };
  constexpr Shape kShapes[] = {
      {FilterType::Off, 1, 0, 0.8f},         {FilterType::LowPass, 0.6f, 0.4f, 0},
      {FilterType::LowPass, 0.75f, 0, 1},    {FilterType::BandPass, 0.55f, 0.5f, 0.3f},
      {FilterType::HighPass, 0.45f, 0.3f, 0}, {FilterType::LowHighPass, 0.7f, 0, 0.5f},
  };
  std::vector<float> samples;
  float out[2 * kMostFrames];
  for (const Shape& shape : kShapes) {
    Project project;
    project.loop = false;
    Track track;
    track.instrument = InstrumentType::Macro;
    track.voices = 4;
    track.level = 0.3f;
    track.pan = 0.3f;
    track.macro.engine = model;
    track.macro.decay = 0.75f;
    track.tone.filter = shape.filter;
    track.tone.cutoff = shape.cutoff;
    track.tone.resonance = shape.resonance;
    track.tone.drive = shape.drive;
    track.tone.hp_cutoff = 0.3f;
    project.tracks.push_back(track);
    Engine engine(6, 0, rate);
    engine.start_workers(0, nullptr, nullptr, true);
    engine.submit(build_snapshot(project, kMaxTracks, 1));
    engine.render(out, kMostFrames);
    for (const int pitch : {38, 45, 57, 72}) engine.live_note(0, uint8_t(pitch), 105);
    const int blocks = rate / 2 / kMostFrames;
    for (int block = 0; block < blocks; ++block) {
      if (block == blocks * 3 / 4) engine.live_note(0, 45, 0);
      engine.render(out, kMostFrames);
      for (int i = 0; i < 2 * kMostFrames; i += kStereoStride) samples.push_back(out[i]);
    }
  }
  emit(scene, samples);
}

void moving_tone(int rate) {
  constexpr Tick kLength = 4 * kTicksPerQuarter;
  SampleData tone;
  tone.channels = 1;
  tone.source_rate = 48000;
  tone.frames = 48000;
  for (int i = 0; i < tone.frames; ++i) tone.pcm.push_back(int16_t(9000 * std::sin(i * 0.03) + 5000 * std::sin(i * 0.17)));
  Project project;
  project.loop = false;
  for (const int model : {13, 19, -1}) {
    const int index = int(project.tracks.size());
    Track track;
    track.voices = 4;
    track.level = 0.3f;
    track.pan = 0.4f * float(index - 1);
    track.tone.filter = index == 1 ? FilterType::HighPass : FilterType::LowPass;
    track.tone.cutoff = 0.55f;
    track.tone.resonance = 0.3f;
    track.tone.drive = 0.4f;
    if (model < 0) {
      track.instrument = InstrumentType::Sampler;
      track.sampler.sample = "tone";
    } else {
      track.macro.engine = model;
      track.macro.decay = 0.8f;
    }
    track.mods[0].type = ModType::Lfo;
    track.mods[0].dest = kParamCutoff;
    track.mods[0].depth = 0.2f;
    project.tracks.push_back(track);
    Clip& clip = project.add_clip(index, kLength);
    project.tracks[size_t(index)].arrangement.push_back({0, clip.id, 0, kLength});
    Lane& lane = clip.lanes.emplace_back();
    lane.param = kParamDrive;
    lane.set_point(0, 0);
    lane.set_point(kLength / 2, 1);
    lane.set_point(kLength - 1, 0);
    for (const Tick start : {Tick(0), kLength / 2})
      for (const int pitch : {48, 55, 60, 64}) {
        Note note;
        note.id = clip.next_note_id++;
        note.start = start;
        note.length = kLength / 2 - 1;
        note.pitch = uint8_t(pitch);
        clip.notes.push_back(note);
      }
    clip.sort();
  }
  Engine engine(16, 0, rate);
  engine.start_workers(0, nullptr, nullptr, true);
  engine.submit(build_snapshot(project, kMaxTracks, 1, [&](const std::string&) { return &tone; }));
  engine.play();
  std::vector<float> samples;
  float out[2 * kMostFrames];
  for (int block = 0; block < 2 * rate / kMostFrames; ++block) {
    engine.render(out, kMostFrames);
    for (int i = 0; i < 2 * kMostFrames; i += kStereoStride) samples.push_back(out[i]);
  }
  emit("moving-tone", samples);
}

void sleeping_group(int rate) {
  constexpr Tick kStep = kTicksPerQuarter * 3 / 2;
  constexpr Tick kGap = 4;
  constexpr int kNotes = 12;
  Project project;
  project.loop = false;
  for (int index = 0; index < 3; ++index) {
    Track track;
    track.instrument = InstrumentType::Macro;
    track.voices = 0;
    track.level = index == 0 ? 1.0f : 0.02f;
    track.macro.engine = 13;
    track.macro.decay = index == 0 ? 0 : 0.7f;
    project.tracks.push_back(track);
    Clip& clip = project.add_clip(index, kNotes * kStep);
    project.tracks[size_t(index)].arrangement.push_back({0, clip.id, 0, kNotes * kStep});
    for (int step = 0; step < kNotes; ++step) {
      Note note;
      note.id = clip.next_note_id++;
      note.start = step * kStep;
      note.length = kStep - kGap;
      note.pitch = uint8_t(48 + 5 * index + 2 * step);
      clip.notes.push_back(note);
    }
    clip.sort();
  }
  Engine engine(6, 0, rate);
  engine.start_workers(0, nullptr, nullptr, true);
  engine.submit(build_snapshot(project, kMaxTracks, 1));
  engine.play();
  constexpr int kFrames = 240;
  const int blocks = rate * 3 / 4 / kFrames;
  std::vector<float> peaks;
  float out[2 * kFrames];
  for (int step = 0; step < kNotes; ++step) {
    float peak = 0;
    for (int block = 0; block < blocks; ++block) {
      engine.render(out, kFrames);
      for (const float x : out) peak = std::max(peak, std::fabs(x));
    }
    peaks.push_back(peak);
  }
  emit("sleeping-group", peaks);
}

void mixed_tone(int rate) {
  constexpr int kStereoTrack = 2;
  SampleData tone;
  tone.channels = 2;
  tone.source_rate = 48000;
  tone.frames = 48000;
  for (int i = 0; i < tone.frames; ++i) {
    tone.pcm.push_back(int16_t(9000 * std::sin(i * 0.03)));
    tone.pcm.push_back(int16_t(6000 * std::sin(i * 0.11)));
  }
  Project project;
  project.loop = false;
  for (int index = 0; index <= kStereoTrack; ++index) {
    Track track;
    track.voices = 4;
    track.level = 0.3f;
    track.pan = 0.5f * float(index - 1);
    if (index > 0) {
      track.tone.filter = FilterType::LowPass;
      track.tone.cutoff = 0.6f;
      track.tone.drive = 0.7f;
    }
    if (index == kStereoTrack) {
      track.instrument = InstrumentType::Sampler;
      track.sampler.sample = "tone";
    } else {
      track.macro.engine = 13;
      track.macro.decay = 0.8f;
    }
    project.tracks.push_back(track);
  }
  Engine engine(16, 0, rate);
  engine.start_workers(0, nullptr, nullptr, true);
  engine.submit(build_snapshot(project, kMaxTracks, 1, [&](const std::string&) { return &tone; }));
  std::vector<float> samples;
  float out[2 * kMostFrames];
  engine.render(out, kMostFrames);
  for (const int pitch : {45, 57})
    for (int index = 0; index <= kStereoTrack; ++index) engine.live_note(index, uint8_t(pitch + 3 * index), 105);
  for (int block = 0; block < rate / kMostFrames; ++block) {
    engine.render(out, kMostFrames);
    for (int i = 0; i < 2 * kMostFrames; i += kStereoStride) samples.push_back(out[i]);
  }
  emit("mixed-tone", samples);
}

void mixed_filters(int rate) {
  constexpr Tick kLength = 4 * kTicksPerQuarter;
  struct Part {
    FilterType filter;
    float cutoff, drive, harmonics, timbre;
  };
  constexpr Part kParts[] = {
      {FilterType::HighPass, 0.4f, 0, 0.2f, 0.35f},
      {FilterType::LowHighPass, 0.7f, 0.6f, 0.45f, 0.8f},
      {FilterType::Off, 1, 0.9f, 0.7f, 0.15f},
      {FilterType::BandPass, 0.55f, 0.3f, 0.95f, 0.6f},
      {FilterType::LowPass, 0.6f, 0.8f, 0.3f, 0.5f},
  };
  Project project;
  project.loop = false;
  for (const Part& part : kParts) {
    const int index = int(project.tracks.size());
    Track track;
    track.voices = 2;
    track.level = 0.25f;
    track.pan = 0.4f * float(index - 2);
    track.macro.engine = 13;
    track.macro.decay = 0.8f;
    track.macro.harmonics = part.harmonics;
    track.macro.timbre = part.timbre;
    track.tone.filter = part.filter;
    track.tone.cutoff = part.cutoff;
    track.tone.resonance = 0.3f;
    track.tone.hp_cutoff = 0.3f;
    track.tone.drive = part.drive;
    project.tracks.push_back(track);
    Clip& clip = project.add_clip(index, kLength);
    project.tracks[size_t(index)].arrangement.push_back({0, clip.id, 0, kLength});
    if (index % 2) {
      Lane& lane = clip.lanes.emplace_back();
      lane.param = kParamTimbre;
      constexpr int kSteps = 12;
      for (int step = 0; step < kSteps; ++step) {
        const float timbre = part.timbre + (step % 2 ? 0.02f : 0);
        lane.set_point(step * kLength / kSteps + step, timbre);
        lane.set_point((step + 1) * kLength / kSteps + step, timbre);
      }
    }
    for (int i = 0; i < 2; ++i) {
      Note note;
      note.id = clip.next_note_id++;
      note.length = kLength - 1;
      note.pitch = uint8_t(43 + 5 * index + 12 * i);
      clip.notes.push_back(note);
    }
  }
  Engine engine(16, 0, rate);
  engine.start_workers(0, nullptr, nullptr, true);
  engine.submit(build_snapshot(project, kMaxTracks, 1));
  engine.play();
  constexpr int kLongCall = 1020;
  std::vector<float> samples;
  float out[2 * kLongCall];
  for (int block = 0; block < 3 * rate / 2 / kLongCall; ++block) {
    engine.render(out, kLongCall);
    for (int i = 0; i < 2 * kLongCall; i += kStereoStride) samples.push_back(out[i]);
  }
  emit("mixed-filters", samples);
}

void metal_bach(int rate) {
  constexpr int kSeconds = 3;
  constexpr Tick kBusiestBar = 12 * 4 * kTicksPerQuarter;
  Track drums;
  drums.instrument = InstrumentType::Sampler;
  const Project project = twill_tests::metal_bach_song(drums);
  Engine engine(64, 0, rate);
  engine.start_workers(0, nullptr, nullptr, true);
  engine.submit(build_snapshot(project, kMaxTracks, 1));
  engine.locate(kBusiestBar);
  engine.play();
  std::vector<float> samples;
  float out[2 * kMostFrames];
  for (int block = 0; block < kSeconds * rate / kMostFrames; ++block) {
    engine.render(out, kMostFrames);
    for (int i = 0; i < 2 * kMostFrames; i += kStereoStride) samples.push_back(out[i]);
  }
  emit("metal-bach", samples);
}

void reverb(const char* scene, bool lofi, int rate) {
  constexpr int kSizes[] = {240, 64, 7, 128, 33};
  auto effects = std::make_unique<Effects>(rate);
  Noise noise;
  std::vector<float> samples;
  float in[2 * kMostFrames], out[2 * kMostFrames];
  int at = 0;
  for (int call = 0; at < 2 * rate; ++call) {
    MixSettings mix;
    mix.reverb_lofi = lofi;
    mix.reverb_size = at < rate ? 0.6f : 0.95f;
    mix.reverb_tone = at < rate ? 0.5f : 0.8f;
    const int frames = kSizes[call % 5];
    for (int i = 0; i < frames; ++i) {
      const bool sounding = (at + i) % rate < rate / 4;
      in[2 * i] = sounding ? 0.5f * noise.next() : 0;
      in[2 * i + 1] = sounding ? 0.25f * noise.next() : 0;
      out[2 * i] = out[2 * i + 1] = 0;
    }
    effects->add_reverb(mix, in, out, frames);
    samples.insert(samples.end(), out, out + 2 * frames);
    at += frames;
  }
  emit(scene, samples);
}

void compressor(int rate) {
  constexpr float kLevels[] = {0, 0.5f, 0.02f, 0, 16.0f, 0, 1.0f, 0.1f};
  std::vector<float> samples, reductions;
  for (const float ratio : {0.1f, 1.0f}) {
    auto effects = std::make_unique<Effects>(rate);
    MixSettings mix;
    mix.comp_threshold = 0.6f;
    mix.comp_ratio = ratio;
    mix.comp_release = 0;
    Noise noise;
    float io[2 * kMostFrames];
    for (const float level : kLevels) {
      for (int at = 0; at < rate / 4; at += kMostFrames) {
        for (float& sample : io) sample = level * noise.next();
        effects->master_compressor(mix, io, kMostFrames);
        const float scale = level > 0 ? 1 / level : 1;
        for (const float sample : io) samples.push_back(sample * scale);
        reductions.push_back(effects->gain_reduction_db());
      }
    }
  }
  emit("compressor-audio", samples);
  emit("compressor-reduction", reductions);
}

}

int main(int argc, char** argv) {
  if (argc != 2) return 2;
  const int rate = std::atoi(argv[1]);
  reverb("reverb-clean", false, rate);
  reverb("reverb-lofi", true, rate);
  compressor(rate);
  voices("additive", 12, rate);
  voices("modal", 20, rate);
  shaped("shaped-wavetable", 13, rate);
  shaped("shaped-pluck", 19, rate);
  shaped("shaped-analog", 8, rate);
  shaped("shaped-strings", 6, rate);
  moving_tone(rate);
  sleeping_group(rate);
  mixed_tone(rate);
  mixed_filters(rate);
  metal_bach(rate);
  voices("swarm", 16, rate);
  voices("virtual-analog", 8, rate);
  std::printf("end\n");
}
