#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../HelperLanesTape.h"
#include "engine/Engine.h"
#include "engine/Sample.h"
#include "engine/Snapshot.h"
#include "model/Project.h"
#include "perf/Counters.h"

namespace {

using namespace twill;
using namespace twill::perf_case;

enum Scene { kSteady, kAutomated, kRisingSend };

uint64_t add_bytes(uint64_t hash, const void* data, size_t size) {
  const auto* bytes = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < size; ++i) hash = (hash ^ bytes[i]) * 1099511628211ull;
  return hash;
}

SampleData make_tone() {
  SampleData tone;
  tone.frames = 60000;
  tone.source_rate = 48000;
  tone.source_channels = tone.channels = 2;
  for (int i = 0; i < tone.frames; ++i) {
    tone.pcm.push_back(int16_t(9000 * std::sin(i * 0.047)));
    tone.pcm.push_back(int16_t(9000 * std::sin(i * 0.031)));
  }
  return tone;
}

void send_to_all_effects(Project& project) {
  for (int i = 0; i < int(project.tracks.size()); ++i) {
    Track& track = project.tracks[size_t(i)];
    track.send_chorus = i == 0 ? 0 : 0.5f;
    track.send_delay = i == 1 ? 0 : 0.4f;
    track.send_reverb = i == 2 ? 0 : 0.6f;
  }
}

Project make_project(int scene) {
  constexpr Tick beat = kTicksPerQuarter;
  const int engines[] = {0, 8, 13};
  Project project;
  project.tempo = 133;
  project.loop = true;
  project.loop_start = 0;
  project.loop_end = beat + 77;
  for (int i = 0; i < 3; ++i) {
    Track track;
    track.voices = 2;
    track.level = 0.6f;
    track.pan = float(i - 1) * 0.4f;
    track.macro.engine = engines[i];
    track.send_reverb = 0.6f;
    if (i == 0) {
      track.instrument = InstrumentType::Sampler;
      track.sampler.sample = "tone";
    }
    project.tracks.push_back(track);
    Clip& clip = project.add_clip(i, 2 * beat);
    for (int k = 0; k < 9; ++k) {
      Note note;
      note.start = k * beat / 5 + i * 11;
      note.length = beat / 6;
      note.pitch = uint8_t(45 + i * 7 + k * 2);
      clip.notes.push_back(note);
    }
    if (scene == kAutomated && i == 0) {
      for (int id : {kParamReverbSize, kParamDelayTime, kParamEqLow, kParamCompThreshold, kParamMasterLevel}) {
        Lane lane;
        lane.param = ParamId(id);
        lane.set_point(0, 0.2f);
        lane.set_point(beat / 2, 0.9f);
        lane.set_point(beat - 1, 0.1f);
        clip.lanes.push_back(lane);
      }
    }
    project.tracks[size_t(i)].arrangement.push_back(Placement{0, project.clips.back().id, 0, 16 * beat});
  }
  if (scene == kAutomated) send_to_all_effects(project);
  return project;
}

Project make_rising_send() {
  constexpr Tick beat = kTicksPerQuarter;
  Project project;
  project.tempo = 133;
  for (int i = 0; i < 2; ++i) {
    Track track;
    track.voices = 1;
    track.macro.engine = i ? 8 : 13;
    project.tracks.push_back(track);
    Clip& clip = project.add_clip(i, 4 * beat);
    Note note;
    note.length = 4 * beat - 1;
    note.pitch = uint8_t(48 + 7 * i);
    clip.notes.push_back(note);
    for (int id : {kParamSendReverb, kParamSendDelay}) {
      Lane lane;
      lane.param = ParamId(id);
      lane.set_point(beat / 2 + 50, 0);
      lane.set_point(beat, 0.8f);
      clip.lanes.push_back(lane);
    }
    project.tracks[size_t(i)].arrangement.push_back(Placement{0, clip.id, 0, 4 * beat});
  }
  return project;
}

void render_grids(Engine& engine, float* out, int frames, uint64_t rendered) {
  for (int at = 0; at < frames;) {
    const int grid = Engine::kSubBlock;
    const int count = std::min(grid - int((rendered + uint64_t(at)) % grid), frames - at);
    engine.render(out + 2 * at, count);
    at += count;
  }
}

void edit_project(Project& project, int edit) {
  project.mix.eq_low = edit % 3 == 1 ? 0.4f : 0;
  project.mix.comp_threshold = edit % 2 ? 0.6f : 0;
  project.mix.reverb_lofi = edit == 3;
  project.mix.limiter = edit != 2;
  project.mix.delay_time = edit % 3 == 2 ? 0.3f : 0.625f;
  project.mix.delay_width = float(edit % 5) * 0.25f;
  project.mix.chorus_rate = float(edit % 4) * 0.3f;
  if (edit == 1) send_to_all_effects(project);
  if (edit == 4)
    for (Track& track : project.tracks) track.send_chorus = track.send_delay = track.send_reverb = 0;
}

void run_scene(int scene, int rate, int helpers, bool allow_workers, const SampleData& tone) {
  static float out[2 * kHelperLaneMaxFrames];
  perf::reset();
  Engine engine(8, 0, rate);
  engine.start_workers(helpers, nullptr, nullptr, true);
  Project project = scene == kRisingSend ? make_rising_send() : make_project(scene);
  auto resolve = [&](const std::string&) { return &tone; };
  uint64_t revision = 1;
  engine.submit(build_snapshot(project, kMaxTracks, revision++, resolve));
  engine.play();
  uint64_t frames_rendered = 0;
  float loudest = 0;
  for (int callback = 0; callback < kHelperLaneCallbacks; ++callback) {
    if (scene != kRisingSend && callback % 7 == 6) {
      engine.collect_garbage();
      edit_project(project, callback / 7);
      engine.submit(build_snapshot(project, kMaxTracks, revision++, resolve));
    }
    if (scene != kRisingSend && callback == 10) engine.preview(&tone);
    if (scene != kRisingSend && callback == 24) engine.set_tempo_override(171);
    if (scene != kRisingSend && callback == 29) engine.stop();
    if (scene != kRisingSend && callback == 32) engine.play();
    const int frames = kHelperLaneCallbackFrames[callback % kHelperLaneCallbackSizes];
    if (scene == kRisingSend && helpers == 0) render_grids(engine, out, frames, frames_rendered);
    else engine.render(out, frames, allow_workers);
    std::vector<float> values(out, out + 2 * frames);
    uint64_t digest = add_bytes(1469598103934665603ull, out, size_t(frames) * 2 * sizeof(float));
    for (int track = 0; track < int(project.tracks.size()); ++track) {
      const float peak = engine.take_track_peak(track);
      digest = add_bytes(digest, &peak, sizeof peak);
      values.push_back(peak);
    }
    const float master = engine.take_master_peak(), reduction = engine.compressor_reduction_db();
    const int active = scene == kRisingSend ? 0 : engine.active_voices();
    const Tick position = engine.position();
    digest = add_bytes(digest, &master, sizeof master);
    digest = add_bytes(digest, &reduction, sizeof reduction);
    digest = add_bytes(digest, &active, sizeof active);
    digest = add_bytes(digest, &position, sizeof position);
    loudest = std::max(loudest, master);
    frames_rendered += uint64_t(frames);
    std::printf("callback %d %d %016llx\n", scene, callback, static_cast<unsigned long long>(digest));
    if (scene == kRisingSend) {
      values.insert(values.end(), {master, reduction, float(position)});
      std::printf("values ");
      for (const float value : values) {
        uint32_t bits;
        std::memcpy(&bits, &value, sizeof bits);
        std::printf("%08x", bits);
      }
      std::printf("\n");
    }
  }
  std::printf("scene %d %d %d %llu %llu %llu %d\n", scene, engine.sample_rate(), engine.workers(),
              static_cast<unsigned long long>(frames_rendered),
              static_cast<unsigned long long>(perf::read(perf::kWetMixDispatches)),
              static_cast<unsigned long long>(perf::read(perf::kEffectDispatches)), int(loudest * 1000));
}

}

int main(int argc, char** argv) {
  if (argc != 4) return 2;
  const SampleData tone = make_tone();
  for (int scene = 0; scene < kHelperLaneSceneCount; ++scene)
    run_scene(scene, std::atoi(argv[1]), std::atoi(argv[2]), std::atoi(argv[3]) != 0, tone);
  std::printf("end\n");
}
