#include "app/BenchmarkProjects.h"

#include <algorithm>
#include <cmath>

#include "app/App.h"

namespace twill {

void build_benchmark_project(App& app, int level) {
  auto layers = std::make_shared<Multisample>();
  layers->name = "Benchmark layers";
  for (int hz : {262, 264}) {
    auto sample = std::make_shared<SampleData>();
    sample->name = std::to_string(hz) + " Hz";
    sample->source_rate = Engine::kSampleRate;
    sample->channels = sample->source_channels = 1;
    sample->frames = sample->source_rate / 2;
    sample->pcm.resize(sample->frames);
    for (int i = 0; i < sample->frames; ++i)
      sample->pcm[i] = int16_t(12000 * std::sin(6.283185307179586 * hz * i / sample->source_rate));
    app.samples_[sample->name] = sample;
    Zone& zone = layers->zones.emplace_back();
    zone.sample = sample->name;
    zone.loop = true;
  }
  app.multisamples_[layers->name] = layers;

  Project& project = app.project();
  constexpr int beats = 16;
  project.tempo = 60.0 * beats / 8.192;
  project.loop_end = beats * kTicksPerQuarter;
  project.mix.comp_threshold = 0.4f;
  const int tracks = level ? level : 2;
  const int chord_size = level ? 2 : 1;
  const Tick step = kTicksPerQuarter / 2;
  constexpr int scale[] = {0, 2, 4, 7, 9};
  for (int i = 0; i < tracks; ++i) {
    Track& track = project.tracks.emplace_back();
    track.name = "Part " + std::to_string(i + 1);
    track.colour = i;
    track.instrument = InstrumentType::Sampler;
    if (level) {
      track.sampler.mode = SamplerMode::Multi;
      track.sampler.preset = layers->name;
    } else {
      track.sampler.sample = layers->zones[i].sample;
      track.sampler.loop = LoopMode::Forward;
    }
    track.voices = chord_size * 2;
    track.level = 0.5f / tracks;
    track.tone.filter = FilterType::LowPass;
    track.tone.cutoff = 0.65f;
    track.tone.drive = 0.2f;
    track.send_chorus = 0.25f;
    track.send_delay = 0.15f;
    track.send_reverb = 0.2f;

    Clip& clip = project.add_clip(i, project.loop_end);
    track.arrangement.push_back({0, clip.id, 0, clip.length});
    for (Tick tick = 0; tick < clip.length; tick += step) {
      const int root = 48 + (i / 5) * 12 + scale[(tick / step + i) % 5];
      for (int n = 0; n < chord_size; ++n) {
        Note& note = clip.notes.emplace_back();
        note.id = clip.next_note_id++;
        note.start = tick;
        note.length = std::min(step * 7 / 4, clip.length - tick);
        note.pitch = uint8_t(root + n * 12);
      }
    }
  }
  app.sync_engine();
}

}
