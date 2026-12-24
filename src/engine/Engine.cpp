#include "engine/Engine.h"
#include "engine/PluckBatch.h"
#include "engine/SamplerRun.h"
#include "engine/WaveOsc.h"
#include "perf/Counters.h"
#include "perf/RealtimeAudit.h"
#ifdef TWILL_VITA_NEON
#include "engine/Neon.h"
#include "engine/WaveGroup.h"
#endif
#ifdef TWILL_VITA_DEV
#include "platform/vita/Dev.h"
#endif

#include <algorithm>
#include <optional>
#include <cstring>
#include <chrono>
#include <system_error>
#include <cfloat>
#include <cmath>
#if defined(__linux__) && !defined(TWILL_PERF_GUEST)
#include <climits>
#include <linux/futex.h>
#include <sched.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif
#ifdef __vita__
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#endif

namespace twill {


namespace {

constexpr float kGlideSeconds = 0.06f;
constexpr float kChokeSeconds = 0.005f;
constexpr float kAudibleTail = 0.03f;  // -30 dB
constexpr float kInaudibleLevel = 3.1623e-5f;
constexpr float kDecayedCeiling = 3.1623e-4f;
constexpr float kHighestResonanceGain = 20;
constexpr float kFullDriveGain = 10;
constexpr float kPostGainRoom = 3.9811f;
constexpr float kFaintestCut = 1.5849e-4f;

inline uint32_t hash_u32(uint32_t h, uint32_t v) {
  h ^= v;
  h *= 16777619u;
  return h;
}

inline uint32_t hash_f32(uint32_t h, float v) {
  uint32_t bits;
  std::memcpy(&bits, &v, sizeof bits);
  return hash_u32(h, bits);
}

uint32_t hash_macro(uint32_t h, const MacroSettings& m) {
  h = hash_u32(h, uint32_t(m.engine));
  h = hash_f32(h, m.harmonics);
  h = hash_f32(h, m.timbre);
  h = hash_f32(h, m.morph);
  h = hash_f32(h, m.decay);
  h = hash_f32(h, m.lpg_colour);
  h = hash_f32(h, m.fm_amount);
  h = hash_f32(h, m.timbre_amount);
  h = hash_f32(h, m.morph_amount);
  h = hash_u32(h, uint32_t(m.output));
  h = hash_u32(h, uint32_t(m.arp_rate));
  return h;
}

uint32_t hash_tone(uint32_t h, const ToneSettings& t) {
  h = hash_u32(h, uint32_t(t.filter));
  h = hash_f32(h, t.cutoff);
  h = hash_f32(h, t.resonance);
  h = hash_f32(h, t.hp_cutoff);
  h = hash_f32(h, t.drive);
  h = hash_f32(h, t.attack);
  h = hash_f32(h, t.decay);
  h = hash_f32(h, t.sustain);
  h = hash_f32(h, t.release);
  h = hash_u32(h, uint32_t(t.amp_mode));
  return h;
}

#ifdef TWILL_VITA_NEON
inline void wait_for_batch_event() {
  asm volatile("wfe" ::: "memory");
}

inline void signal_batch_event() {
  asm volatile("dsb ishst\nsev" ::: "memory");
}
#endif

inline void cpu_relax() {
#if defined(__aarch64__) || defined(__arm__)
  asm volatile("yield");
#elif defined(__x86_64__) || defined(__i386__)
  __builtin_ia32_pause();
#endif
}

inline void wait_for_workers(int& spins) {
#if defined(__vita__)
  if (spins < 4000) {
    ++spins;
    cpu_relax();
  } else {
    std::this_thread::sleep_for(std::chrono::microseconds(20));
  }
#else
  (void)spins;
  cpu_relax();
#endif
}

inline int64_t engine_time_us() {
#ifdef __vita__
  return int64_t(sceKernelGetProcessTimeWide());
#else
  return int64_t(std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count());
#endif
}

// A track's settings with a note's parameter locks on top.
struct Settings {
  MacroSettings macro;
  SnapSampler sampler;
  ToneSettings tone;
};
Settings locked(const SnapTrack& t, const Note& n, const LaneValue* lanes = nullptr, int lane_count = 0) {
  Settings s{t.macro, t.sampler, t.tone};
  // Automation first, then the note's own locks.
  for (int i = 0; i < lane_count; ++i) {
    const ParamId id = lanes[i].id;
    if (id >= 40 && id < 60) s.tone.set(id, lanes[i].value);
    else if (id >= 20 && id < 40) s.sampler.set(id, lanes[i].value);
    else if (id < 20) s.macro.set(id, lanes[i].value);
  }
  for (int i = 0; i < n.num_locks; ++i) {
    const ParamId id = n.locks[i].id;
    const float v = n.locks[i].value;
    if (id >= 40 && id < 60) s.tone.set(id, v);
    else if (id >= 20 && id < 40) s.sampler.set(id, v);
    else if (id < 20) s.macro.set(id, v);
  }
  return s;
}

bool shapes_voice(ParamId id) { return id < 20 || (id >= 40 && id < 60); }

float hold_tolerance(const SnapTrack& t, ParamId id) {
  if (id == kParamCutoff || id == kParamResonance) return 1.0f / 8192;
  if (t.instrument != InstrumentType::Macro || (t.macro.engine != 13 && t.macro.engine != 19)) return 0;
  if (id == kParamTimbre || id == kParamMorph) return 1.0f / 1024;
  return id == kParamHarmonics ? 1.0f / 8192 : 0;
}

MacroParams macro_params_for(const MacroSettings& s, const ToneSettings& tone, float note) {
  MacroParams p;
  p.engine = s.engine;
  p.harmonics = s.harmonics;
  p.timbre = s.timbre;
  p.morph = s.morph;
  p.decay = s.decay;
  p.lpg_colour = s.lpg_colour;
  p.fm_amount = s.fm_amount;
  p.timbre_amount = s.timbre_amount;
  p.morph_amount = s.morph_amount;
  p.use_lpg = tone.amp_mode == 0;
  p.note = note;
  return p;
}

}  // namespace

template <int Rate>
static float glide_step_at() {
  return 1.0f - std::exp(-float(Engine::kSubBlock) / (kGlideSeconds * Rate));
}

Engine::Engine(int max_voices, int max_synth_voices, int sample_rate)
    : sample_rate_(supports_rate(sample_rate) ? sample_rate : kSampleRate),
      cut_samples_(sample_rate_ / 200),
      quiet_blocks_(quiet_blocks_to_free(sample_rate_)),
      settle_blocks_(quiet_blocks_ / 4),
      ring_samples_(max_ring_samples(sample_rate_)),
      sample_step_(double(kSampleRate) / sample_rate_),
      glide_step_(sample_rate_ == 24000   ? glide_step_at<24000>()
                  : sample_rate_ == 32000 ? glide_step_at<32000>()
                                          : glide_step_at<48000>()),
      effects_(std::make_unique<Effects>(sample_rate_)) {
  max_synth_voices_ = max_synth_voices > 0 && max_synth_voices < max_voices ? max_synth_voices : 0;
  reset_midi_cc();
  max_voices_ = std::max(1, std::min(max_voices, kMaxVoices));
  const int slots = max_voices_ + kCutReserve;
  voices_.reserve(size_t(slots));
  for (int i = 0; i < slots; ++i) {
    voices_.push_back(std::make_unique<Voice>(sample_rate_));
    voices_.back()->tone.reset();
  }
  prepared_.resize(voices_.size());
  control_cache_.resize(voices_.size());
  filter_cache_.resize(voices_.size());
  macro_cache_.resize(voices_.size());
  jobs_.resize(voices_.size());
  job_out_.resize(voices_.size());
  task_costs_.resize(voices_.size());
  task_order_.resize(voices_.size());
  ordered_costs_.resize(voices_.size());
#ifndef TWILL_VITA_NEON
  for (int lane = 0; lane < kMaxPlanLanes; ++lane) {
    plan_voice_lanes_[lane].reserve(voices_.size());
    plan_mix_lanes_[lane].reserve(2 * kMaxPlanLanes);
  }
#endif
  voice_zones_.reset(new std::atomic<int32_t>[voices_.size()]);
  for (size_t i = 0; i < voices_.size(); ++i) voice_zones_[i].store(-1);
  // Each voice's noise generator starts the same way every time, so a render is repeatable, and
  // differently from the others', so voices don't share their noise.
  for (size_t i = 0; i < voices_.size(); ++i) voices_[i]->synth.seed_random(0x21u + uint32_t(i) * 0x9E3779B9u);
}

void Engine::request_worker_stop() {
  quit_workers_.store(true, std::memory_order_release);
  wake_sleepers();
}

Engine::~Engine() {
  if (!workers_.empty()) {
    request_worker_stop();
    for (std::thread& w : workers_) w.join();
  }
#ifdef __vita__
  if (wake_flag_ >= 0) sceKernelDeleteEventFlag(wake_flag_);
#elif defined(__APPLE__)
  for (auto signal : wake_signals_)
    if (signal) dispatch_release(signal);
#endif
  if (Snapshot* s = incoming_.exchange(nullptr, std::memory_order_acq_rel)) {
    perf::add(perf::kEngineSnapshotsDeleted);
    delete s;
  }
#ifdef TWILL_VITA_DEV
  if (deferred_) {
    perf::add(perf::kEngineSnapshotsDeleted);
    deferred_.reset();
  }
#endif
  collect_garbage();
  if (snap_) {
    perf::add(perf::kEngineSnapshotsDeleted);
    delete snap_;
  }
}

void Engine::sounding_zones(int track, std::vector<int>& out) const {
  out.clear();
  for (size_t i = 0; i < voices_.size(); ++i) {
    const int32_t v = voice_zones_[i].load(std::memory_order_relaxed);
    if (v >= 0 && (v >> 20) == track) out.push_back(v & 0xFFFFF);
  }
}

void Engine::submit(std::unique_ptr<Snapshot> snapshot) {
  perf::add(perf::kEngineSnapshotsSubmitted);
#ifdef TWILL_VITA_DEV
  deferred_ = std::move(snapshot);
  collect_garbage();
#else
  collect_garbage();
  Snapshot* s = snapshot.release();
  Snapshot* stale = incoming_.exchange(s, std::memory_order_acq_rel);
  if (stale) {
    perf::add(perf::kEngineSnapshotsDeleted);
    delete stale;
  }
#endif
}

void Engine::collect_garbage() {
  Snapshot* s;
  while (outgoing_.pop(s)) {
    perf::add(perf::kEngineSnapshotsDeleted);
    delete s;
  }
#ifdef TWILL_VITA_DEV
  if (deferred_) {
    Snapshot* stale = incoming_.exchange(deferred_.release(), std::memory_order_acq_rel);
    if (stale) {
      perf::add(perf::kEngineSnapshotsDeleted);
      delete stale;
    }
  }
#endif
}

void Engine::play() {
#ifdef TWILL_VITA_DEV
  ready_after_ = callbacks() + 2;
  const auto limit = next_limit_;
  next_limit_ = 0;
#else
  constexpr unsigned limit = 0;
#endif
  if (commands_.push(Command{Command::Play, 0, 0, double(limit), nullptr})) play_requested_ = true;
}
void Engine::stop() {
  if (commands_.push(Command{Command::Stop, 0, 0, 0, nullptr})) play_requested_ = false;
}
void Engine::set_tempo_override(double bpm) { commands_.push(Command{Command::Tempo, 0, 0, bpm, nullptr}); }
void Engine::locate(Tick t) { commands_.push(Command{Command::Locate, 0, 0, double(t), nullptr}); }
void Engine::audition(int track, uint8_t pitch, float seconds) {
  commands_.push(Command{Command::Audition, track, pitch, double(seconds), nullptr});
#ifdef TWILL_VITA_DEV
  ready_after_ = callbacks() + 2;
#endif
}
void Engine::live_note(int track, uint8_t pitch, uint8_t velocity) {
  commands_.push(Command{velocity ? Command::LiveOn : Command::LiveOff, track, pitch, double(velocity), nullptr});
#ifdef TWILL_VITA_DEV
  ready_after_ = callbacks() + 2;
#endif
}

void Engine::midi_note(const SnapTrack& t, uint8_t pitch, uint8_t velocity, int64_t gate) {
  const uint8_t ch = uint8_t(t.midi_channel & 15);
  if (gate <= 0) {  // live: out at once; the note off comes from the keyboard
    midi_out_.push(MidiEvent{MidiEvent::Now, clock_, 0, MidiMessage{uint8_t(0x90 | ch), pitch, velocity}});
    return;
  }
  midi_out(MidiMessage{uint8_t(0x90 | ch), pitch, velocity}, clock_);
  for (PendingOff& p : pending_offs_)
    if (p.samples <= 0) {
      p = PendingOff{uint8_t(0x80 | ch), pitch, gate};
      ++pending_count_;
      return;
    }
  midi_out(MidiMessage{uint8_t(0x80 | ch), pitch, 0}, clock_);  // no room to wait: end it now
}

void Engine::send_cc(int track, int which, int value) {
  const SnapTrack& t = snap_->tracks[size_t(track)];
  value = std::max(0, std::min(127, value));
  if (track < kMaxTracks) {
    if (cc_sent_[track][which] == value) return;
    cc_sent_[track][which] = int16_t(value);
  }
  midi_out(MidiMessage{uint8_t(0xB0 | (t.midi_channel & 15)), uint8_t(t.midi_cc[which] & 127), uint8_t(value)}, clock_);
}

void Engine::update_midi_cc(int row) {
  for (int ti = 0; ti < int(snap_->tracks.size()) && ti < kMaxTracks; ++ti) {
    if (snap_->tracks[size_t(ti)].instrument != InstrumentType::MidiOut) continue;
    for (int li = 0; li < lane_counts_[ti]; ++li) {
      const ParamId id = lane_ids_[ti][li];
      if (id != kParamMidiCcA && id != kParamMidiCcB) continue;
      const int which = id - kParamMidiCcA;
      if (clock_ < cc_held_until_[ti][which]) continue;
      send_cc(ti, which, int(std::lround(lane_values_[ti][li][row])));
    }
  }
}

void Engine::reset_midi_cc() {
  for (auto& t : cc_sent_) t[0] = t[1] = -1;
  for (auto& t : cc_held_until_) t[0] = t[1] = 0;
}

void Engine::flush_midi_notes() {
  pending_count_ = 0;
  for (PendingOff& p : pending_offs_)
    if (p.samples > 0) {
      midi_out(MidiMessage{p.status, p.pitch, 0}, clock_);
      p.samples = 0;
    }
}

void Engine::preview(const SampleData* sample) {
  commands_.push(Command{Command::Preview, 0, 0, 0, sample});
#ifdef TWILL_VITA_DEV
  ready_after_ = preview_fence_ = callbacks() + 2;
#endif
}

#ifdef TWILL_VITA_DEV
void Engine::finish_dev_block(unsigned frames) {
  active_preview_ = preview_;
  if (!playing()) {
    const bool silent = !preview_ && std::none_of(voices_.begin(), voices_.end(),
                                                 [](const auto& voice) { return voice->track >= 0; });
    quiet_callback_ = silent ? callbacks() : 0;
  } else {
    quiet_callback_ = 0;
  }
  if (!remaining_) return;
  if (remaining_ > frames) {
    remaining_ -= frames;
    return;
  }
  play_requested_ = false;
  apply_command(Command{Command::Stop, 0, 0, 0, nullptr});
  benchmark_done_ = true;
}
#endif

void Engine::apply_command(const Command& c) {
  switch (c.kind) {
    case Command::Play:
#ifdef TWILL_VITA_DEV
      remaining_ = unsigned(c.value);
      if (remaining_) grid_origin_ = clock_;
#endif
      reset_midi_cc();  // lanes send their values again from here
      if (!playing_.load() && snap_ && snap_->midi_clock_out) {
        midi_out(MidiMessage{0xFA, 0, 0}, clock_);  // start; the first clock goes with it
        next_midi_clock_ = double(clock_);
      }
      if (!playing_.load()) {
        elapsed_ = 0;
        // Free-running LFOs start from the top with playback, so a song plays the same each time.
        for (auto& t : track_lfo_phase_) std::fill(std::begin(t), std::end(t), 0.0f);
        for (auto& t : track_lfo_random_)
          for (float& r : t) {
            rng_ = rng_ * 1664525u + 1013904223u;
            r = (rng_ >> 8) / float(1 << 24) * 2 - 1;
          }
      }
      if (!playing_.load()) {
        started_at_ = tick_;
        first_block_ = true;
        looped_ = false;
      }
      playing_.store(true);
      anchor_tick_ = tick_;
      anchor_clock_ = clock_;
      break;
    case Command::Stop:
#ifdef TWILL_VITA_DEV
      remaining_ = 0;
#endif
      if (playing_.load() && snap_ && snap_->midi_clock_out) midi_out(MidiMessage{0xFC, 0, 0}, clock_);
      playing_.store(false);
      release_all();
      flush_midi_notes();
#if TWILL_PLUGINS
      plugins_all_off();
#endif
      break;
    case Command::Locate:
      reset_midi_cc();
      tick_ = anchor_tick_ = c.value;
      anchor_clock_ = clock_;
      started_at_ = tick_;
      first_block_ = true;
      looped_ = false;
      position_.store(Tick(tick_));
  elapsed_ticks_.store(elapsed_, std::memory_order_relaxed);
      break;
    case Command::Audition:
      if (snap_ && c.track >= 0 && c.track < int(snap_->tracks.size())) {
        Note n;
        n.pitch = c.pitch;
        n.velocity = 102;  // 0.8 of full scale
        const SnapTrack& t = snap_->tracks[size_t(c.track)];
        const int64_t gate = std::max<int64_t>(kSubBlock, int64_t(c.value * sample_rate_));
#if TWILL_PLUGINS
        if (t.instrument == InstrumentType::Plugin) {
          plugin_note(c.track, c.pitch, uint8_t(n.velocity), gate);
          break;
        }
#endif
        if (t.instrument == InstrumentType::MidiOut) {  // heard on the MIDI device
          midi_note(t, c.pitch, uint8_t(n.velocity), gate);
          break;
        }
        if (start_multi(c.track, t, n, gate, false)) break;
        Voice* v = allocate(c.track, t, c.pitch);
        start_voice(*v, c.track, n, gate, false);
      }
      break;
    case Command::Tempo:
      tempo_override_ = c.value;
      anchor_tick_ = tick_;  // the new tempo takes effect from here
      anchor_clock_ = clock_;
      if (snap_ && moving_) refresh_lfo_steps();
      break;
    case Command::Preview:
      preview_ = c.sample;
#ifdef TWILL_VITA_DEV
      active_preview_ = preview_;
#endif
      preview_pos_ = 0;
      preview_at_ = 0;
      break;
    case Command::LiveOn:
      if (snap_ && c.track >= 0 && c.track < int(snap_->tracks.size())) {
        const SnapTrack& t = snap_->tracks[size_t(c.track)];
#if TWILL_PLUGINS
        if (t.instrument == InstrumentType::Plugin) {
          plugin_note(c.track, c.pitch, uint8_t(c.value), 0);
          break;
        }
#endif
        if (t.instrument == InstrumentType::MidiOut) {
          midi_note(t, c.pitch, uint8_t(c.value), 0);
          break;
        }
        Note n;
        n.pitch = c.pitch;
        n.velocity = uint8_t(c.value);
        if (start_multi(c.track, t, n, INT64_MAX / 2, true)) break;
        Voice* v = allocate(c.track, t, c.pitch);
        start_voice(*v, c.track, n, INT64_MAX / 2, false);
        v->live = v->track == c.track;
      }
      break;
    case Command::LiveOff:
#if TWILL_PLUGINS
      if (snap_ && c.track >= 0 && c.track < int(snap_->tracks.size()) &&
          snap_->tracks[size_t(c.track)].instrument == InstrumentType::Plugin) {
        plugin_event(c.track, c.pitch, 0, clock_);
        break;
      }
#endif
      if (snap_ && c.track >= 0 && c.track < int(snap_->tracks.size()) &&
          snap_->tracks[size_t(c.track)].instrument == InstrumentType::MidiOut) {
        midi_out_.push(MidiEvent{MidiEvent::Now, clock_, 0,
                                 MidiMessage{uint8_t(0x80 | (snap_->tracks[size_t(c.track)].midi_channel & 15)), c.pitch, 0}});
        break;
      }
      for (auto& v : voices_)
        if (v->live && v->track == c.track && v->note.pitch == c.pitch && v->gate > 0) {
          v->live = false;
          if (!v->one_shot) release(*v, clock_);
        }
      break;
  }
}

Engine::Voice* Engine::allocate(int track, const SnapTrack& t, uint8_t pitch) {
  const bool kit = t.instrument == InstrumentType::Sampler && t.sampler.mode == SamplerMode::Kit;
  auto same = [&](const Voice& v) { return v.track == track && v.cut_left == 0 && (!kit || v.note.pitch == pitch); };
  const bool synth = t.instrument == InstrumentType::Macro;
  // Mono tracks keep one note, like a mono synth (in a kit: one per drum). A synth keeps its voice,
  // for legato and glide (its envelope dips to the new note, Adsr::retrigger); a sample's note is
  // cut, fading out, and the new one starts on another voice.
  if (t.voices == 1)
    for (auto& v : voices_)
      if (same(*v)) {
        if (synth || t.instrument == InstrumentType::Wave) return v.get();
        cut(*v);
      }
  // At the track's polyphony: take its oldest held note.
  int held = 0;
  Voice* oldest_held = nullptr;
  for (auto& v : voices_)
    if (same(*v) && v->gate > 0) {
      ++held;
      if (!oldest_held || v->started < oldest_held->started) oldest_held = v.get();
    }
  if (held >= t.voices && oldest_held) cut(*oldest_held);
  return any_voice(synth);
}

void Engine::cut(Voice& v) {
  if (v.track < 0 || v.cut_left > 0) return;
  v.cut_left = cut_samples_;
  v.gate = 0;  // no longer a held note: not counted, not released again
  v.live = false;
  v.released = clock_;
}

Engine::Voice* Engine::any_voice(bool synth) {
  perf::add(perf::kEngineVoiceRequests);
  int synths = 0, busy = 0;
  Voice* free_voice = nullptr;
  for (auto& v : voices_) {
    if (v->track < 0) {
      if (!free_voice) free_voice = v.get();
      continue;
    }
    if (v->cut_left > 0) continue;
    ++busy;
    synths += v->instrument == InstrumentType::Macro;
  }
  const bool synth_only = synth && max_synth_voices_ && synths >= max_synth_voices_;
  if (free_voice && busy < max_voices_ && !synth_only) return free_voice;
  // At the limit: the oldest released note (of the synth voices, if that's the limit), else the
  // oldest held one, fades out to make room.
  Voice* best = nullptr;
  for (auto& v : voices_) {
    if (v->track < 0 || v->cut_left > 0) continue;
    if (synth_only && v->instrument != InstrumentType::Macro) continue;
    bool better = !best || (v->gate == 0 && best->gate > 0) ||
                  ((v->gate == 0) == (best->gate == 0) && v->started < best->started);
    if (better) best = v.get();
  }
  // Count it if what's cut off is a held note, or a tail still loud enough to notice going (above
  // -30 dB), so the app can say so. Quieter tails vanish unnoticed in a mix.
  if (best && (best->gate > 0 || best->last_peak * best->gain > kAudibleTail))
    voices_stolen_.store(voices_stolen_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
  if (best) cut(*best);
  if (free_voice) return free_voice;
  // The reserve is in use too (many cuts at once): the voice nearest the end of its fade, at once.
  Voice* last = nullptr;
  for (auto& v : voices_)
    if (v->cut_left > 0 && (!last || v->cut_left < last->cut_left)) last = v.get();
  return last ? last : best ? best : voices_[0].get();
}

bool Engine::start_sampler(Voice& v, const SnapTrack& t, const Note& n, int zone) {
  v.xfade = 0;  // set for a multisample zone below
  const Settings s = locked(t, n);
  const SnapSampler& sm = s.sampler;
  v.pan = 0;
  v.send_add[0] = v.send_add[1] = v.send_add[2] = 0;
  v.choke = 0;
  v.done = false;
  v.dir = 1;
  const SampleData* smp = nullptr;
  double semitones = 0;
  float a = sm.start, b = sm.end;
  LoopMode loop = sm.loop;
  float la = sm.loop_start, lb = sm.loop_end;
  bool reverse = sm.reverse;
  int frames_a = -1, frames_b = -1, frames_la = -1, frames_lb = -1;  // multi: in frames, not fractions

  switch (sm.mode) {
    case SamplerMode::Multi: {
      if (zone < 0 || zone >= int(t.zones.size())) return false;
      const SnapZone& z = t.zones[size_t(zone)];
      smp = z.sample;
      semitones = z.tune_after_keytrack ? (n.pitch - z.root) * z.keytrack + z.tune
                                        : (n.pitch - z.root + z.tune) * z.keytrack;
      semitones += sm.fine;
      v.gain = (1 - z.veltrack + z.veltrack * n.velocity / 127.0f) * z.gain;
      v.pan = z.pan;
      frames_a = z.begin, frames_b = z.end, frames_la = z.loop_a, frames_lb = z.loop_b;
      v.xfade = z.loop ? z.xfade : 0;
      v.xfade_linear = z.xfade_linear;
      loop = z.loop ? LoopMode::Forward : LoopMode::Off;
      reverse = false;
      break;
    }
    case SamplerMode::Single:
      smp = t.sample;
      semitones = n.pitch - sm.root + sm.fine;
      break;
    case SamplerMode::Slice: {
      smp = t.sample;
      const int i = n.pitch - sm.root;
      if (sm.slice_transients && t.sample) {
        const std::vector<int>& pts = t.slice_points;
        if (i < 0 || i + 1 >= int(pts.size())) return false;
        a = float(pts[size_t(i)]) / t.sample->frames;
        b = float(pts[size_t(i) + 1]) / t.sample->frames;
      } else {
        if (i < 0 || i >= sm.slices) return false;
        const float w = (b - a) / sm.slices;
        a = sm.start + w * i;
        b = a + w;
      }
      la = a, lb = b;  // a loop, if on, stays inside the slice
      semitones = sm.fine;
      break;
    }
    case SamplerMode::Kit: {
      const int i = n.pitch - kKitFirstNote;
      if (i < 0 || i >= kKitSlots) return false;
      smp = t.kit[i];
      semitones = sm.kit[i].tune + sm.fine;
      v.gain *= sm.kit[i].level;
      v.pan = sm.kit[i].pan;
      v.send_add[0] = sm.kit[i].send_chorus;
      v.send_add[1] = sm.kit[i].send_delay;
      v.send_add[2] = sm.kit[i].send_reverb;
      v.choke = sm.kit[i].choke;
      if (const float secs = kit_decay_seconds(sm.kit[i].decay); secs > 0)
        v.fade_per_block = std::pow(0.001f, float(kSubBlock) / (secs * float(sample_rate_)));  // -60 dB in secs
      a = 0, b = 1, la = 0, lb = 1;
      loop = LoopMode::Off;
      reverse = false;
      break;
    }
  }
  if (!smp || smp->frames < 2) return false;
  const int frames = smp->frames;
  v.sample = smp;
  v.begin = std::max(0, std::min(frames - 1, int(a * frames)));
  v.end = std::max(v.begin + 1, std::min(frames, int(b * frames)));
  v.loop_a = std::max(v.begin, std::min(v.end - 1, int(la * frames)));
  v.loop_b = std::max(v.loop_a + 1, std::min(v.end, int(lb * frames)));
  if (frames_a >= 0) {
    v.begin = std::max(0, std::min(frames - 1, frames_a));
    v.end = std::max(v.begin + 1, std::min(frames, frames_b));
    v.loop_a = std::max(v.begin, std::min(v.end - 1, frames_la));
    v.loop_b = std::max(v.loop_a + 1, std::min(v.end, frames_lb));
  }
  v.loop = loop;
  v.inc = v.base_inc = std::pow(2.0, semitones / 12.0) * sample_step_;
  if (reverse) {
    v.pos = v.end - 1;
    v.dir = -1;
  } else {
    v.pos = v.begin;
  }

  // Choke: other notes on this track in the same group stop quickly.
  if (v.choke > 0)
    for (auto& o : voices_)
      if (o.get() != &v && o->track == v.track && o->choke == v.choke) o->env.kill(kChokeSeconds);
  return true;
}

void Engine::start_voice(Voice& v, int track, const Note& n, int64_t gate, bool legato, int zone) {
  const SnapTrack& t = snap_->tracks[size_t(track)];
  const bool waving =
      v.track >= 0 && v.instrument == InstrumentType::Wave && t.instrument == InstrumentType::Wave;
  const bool sounding = waving || (v.track >= 0 && !v.asleep && v.instrument == InstrumentType::Macro);
  v.track = track;
  v.cut_left = 0;
  v.instrument = t.instrument;
  v.note = n;
  v.gain = n.velocity / 127.0f;
  v.gate = gate;
  v.quiet = 0;
  v.settled = 0;
  v.asleep = !sounding && t.instrument == InstrumentType::Macro && grid_clock() % kSubBlock != 0;
  if (!sounding) {
    v.synth.realign();
    v.synth.silence_strings();
    if (!legato) v.env.reset();
  }
  v.block_peak = 0;
  v.residue_low = FLT_MAX, v.residue_high = -FLT_MAX;
  v.last_peak = 0;
  v.started = clock_;  // clock_ is the start of the current sub-block
  v.live = false;
  v.one_shot = false;
  v.zone = zone;
  v.fade = 1;
  v.fade_per_block = 1;
  if (!legato) {  // a legato note carries its modulators on, as it does the amp envelope
    v.mod_started = clock_;
    for (int m = 0; m < kModulators; ++m) {
      v.mod_phase[m] = 0;
      rng_ = rng_ * 1664525u + 1013904223u;
      v.mod_random[m] = (rng_ >> 8) / float(1 << 24) * 2 - 1;
      v.mod_out[m] = 0;
      v.mod_age[m] = kHoldGrids;
    }
  }
  if (!legato) update_modulators(v, t, clock_);  // a legato note's are already running
  const Settings s = locked(t, n);
  if (t.instrument == InstrumentType::Sampler) {
    v.tone.reset();
    v.env.reset();
    if (!start_sampler(v, t, n, zone)) {
      v.track = -1;  // nothing to play (no sample, or the note has no slice or kit slot)
      return;
    }
    // Kit drums are one-shots: the note's end doesn't release them. They stop at the end of the
    // sample, or early when choked, stolen (a drum hit again at one voice per drum) or stopped.
    if (t.sampler.mode == SamplerMode::Kit ||
        (t.sampler.mode == SamplerMode::Multi && zone >= 0 && zone < int(t.zones.size()) && t.zones[size_t(zone)].one_shot)) {
      v.one_shot = true;
      v.gate = INT64_MAX / 2;
    }
    v.env.gate_on();
    return;
  }
  std::fill(std::begin(v.send_add), std::end(v.send_add), 0.0f);
  const float note = float(n.pitch);
  if (t.instrument == InstrumentType::Wave) {
    v.pitch_target = note;
    if (!legato || !n.glide) v.glide_note = note;
    if (!waving) {
      v.wave_phase = 0;
      v.tone.reset();
      v.env.reset();
    }
    if (legato) v.env.resume();
    else v.env.retrigger();
    return;
  }
  // Macro oscillator.
  if (legato) {
    v.pitch_target = note;  // a gliding note slews from the current pitch; others go straight there
    if (!n.glide) v.glide_note = note;
    v.synth.legato_on();    // reopens the gate without a new edge if the last note just ended
    v.env.resume();
  } else {
    v.params = macro_params_for(s.macro, s.tone, note);
    v.glide_note = v.pitch_target = note;
    v.synth.note_on();
    v.env.retrigger();
  }
}

bool Engine::start_multi(int track, const SnapTrack& t, const Note& n, int64_t gate, bool live) {
  if (t.instrument != InstrumentType::Sampler || t.sampler.mode != SamplerMode::Multi) return false;
  // The zones this note plays: those holding its key and velocity, of each round robin only its
  // turn, and of each random group one.
  constexpr int kMaxLayers = 16;
  int play[kMaxLayers], count = 0;
  const int tr = std::min(track, kMaxTracks - 1);
  bool turned[kSeqGroups] = {};
  int candidates[kSeqGroups] = {}, pick[kSeqGroups];
  bool last_there[kSeqGroups] = {};
  // One random number for the note, for zones that play over a range of it.
  rng_ = rng_ * 1664525u + 1013904223u;
  const float chance = (rng_ >> 8) / float(1 << 24);
  auto matches = [&](const SnapZone& z) {
    return n.pitch >= z.lo_key && n.pitch <= z.hi_key && n.velocity >= z.lo_vel && n.velocity <= z.hi_vel &&
           chance >= z.lo_rand && (chance < z.hi_rand || z.hi_rand >= 1);
  };
  auto is_random = [](const SnapZone& z) { return z.seq == SeqMode::Random || z.seq == SeqMode::TrueRandom; };
  // Random groups: count the zones the note could play, then choose one (a Random group never the
  // one it played last, when there's another).
  for (int i = 0; i < int(t.zones.size()); ++i) {
    const SnapZone& z = t.zones[size_t(i)];
    if (!is_random(z) || !matches(z)) continue;
    const int g = z.seq_group % kSeqGroups;
    ++candidates[g];
    if (z.seq == SeqMode::Random && i == seq_last_[tr][g]) last_there[g] = true;
  }
  for (int g = 0; g < kSeqGroups; ++g) {
    pick[g] = -1;
    const bool skip_last = last_there[g] && candidates[g] > 1;
    if (candidates[g] == 0) continue;
    rng_ = rng_ * 1664525u + 1013904223u;
    pick[g] = int((rng_ >> 8) % uint32_t(candidates[g] - (skip_last ? 1 : 0)));  // the pick-th, counting on
  }
  for (int i = 0; i < int(t.zones.size()); ++i) {
    const SnapZone& z = t.zones[size_t(i)];
    if (!matches(z)) continue;
    const int g = z.seq_group % kSeqGroups;
    if (is_random(z)) {
      if (pick[g] < 0) continue;
      if (z.seq == SeqMode::Random && i == seq_last_[tr][g] && candidates[g] > 1) continue;
      if (pick[g]-- == 0) {
        if (count < kMaxLayers) play[count++] = i;
        seq_last_[tr][g] = i;
        pick[g] = -1;
      }
      continue;
    }
    if (z.seq == SeqMode::RoundRobin && z.seq_length > 0) {
      turned[g] = true;
      if (seq_turn_[tr][g] % z.seq_length + 1 != z.seq_position) continue;
    }
    if (count < kMaxLayers) play[count++] = i;
  }
  for (int g = 0; g < kSeqGroups; ++g)
    if (turned[g]) ++seq_turn_[tr][g];
  if (count == 0) return true;

  // Polyphony in notes: a mono track lets its last note go; at the limit, the oldest held note goes.
  int held = 0;
  uint64_t oldest = UINT64_MAX;
  int oldest_pitch = -1;
  for (size_t i = 0; i < voices_.size(); ++i) {
    const Voice* v = voices_[i].get();
    if (v->track == track && v->gate > 0) {
      // Count each note once, by its oldest layer (layers start together: the first of those).
      bool first = true;
      for (size_t j = 0; j < voices_.size() && first; ++j) {
        const Voice* o = voices_[j].get();
        if (j != i && o->track == track && o->gate > 0 && o->note.pitch == v->note.pitch &&
            (o->started < v->started || (o->started == v->started && j < i)))
          first = false;
      }
      if (!first) continue;
      ++held;
      if (v->started < oldest) oldest = v->started, oldest_pitch = v->note.pitch;
    }
  }
  if (held >= t.voices && oldest_pitch >= 0)
    for (auto& v : voices_)
      if (v->track == track && v->gate > 0 && (t.voices == 1 || v->note.pitch == oldest_pitch)) cut(*v);
  for (int k = 0; k < count; ++k) {
    Voice* v = any_voice(false);
    start_voice(*v, track, n, gate, false, play[k]);
    v->live = live && v->track == track;
  }
  return true;
}

void Engine::start_note(int track, const Note& n, double tps) {
  perf::add(perf::kEngineNotesStarted);
  if (note_probe_) {
    *note_probe_ = true;
    return;
  }
  if (n.probability < 100) {
    rng_ ^= rng_ << 13;
    rng_ ^= rng_ >> 17;
    rng_ ^= rng_ << 5;
    if (int(rng_ % 100) >= n.probability) return;
  }
  const SnapTrack& t = snap_->tracks[size_t(track)];
#if TWILL_PLUGINS
  if (t.instrument == InstrumentType::Plugin) {
    plugin_note(track, n.pitch, n.velocity, std::max<int64_t>(kSubBlock, int64_t(n.length / tps)));
    if (observer_) observer_->note_on(track, n.pitch, clock_, MacroParams());
    return;
  }
#endif
  if (t.instrument == InstrumentType::MidiOut) {
    const int64_t gate = std::max<int64_t>(kSubBlock, int64_t(n.length / tps));
    // Locked controllers go out just before the note, and hold until it ends.
    for (int i = 0; i < n.num_locks; ++i) {
      const ParamId id = n.locks[i].id;
      if (id != kParamMidiCcA && id != kParamMidiCcB) continue;
      const int which = id - kParamMidiCcA;
      send_cc(track, which, int(std::lround(n.locks[i].value)));
      if (track < kMaxTracks) cc_held_until_[track][which] = clock_ + uint64_t(gate);
    }
    midi_note(t, n.pitch, n.velocity, gate);
    if (observer_) observer_->note_on(track, n.pitch, clock_, MacroParams());
    return;
  }
  if (start_multi(track, t, n, std::max<int64_t>(kSubBlock, int64_t(n.length / tps)), false)) {
    if (observer_) observer_->note_on(track, n.pitch, clock_, MacroParams());
    return;
  }
  Voice* v = allocate(track, t, n.pitch);
  // Legato (no retrigger) on a one-voice macro track, when this note overlaps the last or starts
  // where it ended (its gate closed within the last couple of grid blocks): for gliding notes, and
  // for every note on a legato track.
  const bool touching =
      v->track == track && !v->live && (v->gate > 0 || clock_ - v->released <= uint64_t(2 * kSubBlock));
  const bool legato =
      t.instrument != InstrumentType::Sampler && t.voices == 1 && touching && (n.glide || t.legato);
  start_voice(*v, track, n, std::max<int64_t>(kSubBlock, int64_t(n.length / tps)), legato);
  if (observer_ && v->track == track) observer_->note_on(track, n.pitch, clock_, v->params);
}

void Engine::schedule(double t0, double t1) {
  const double tps = tempo() * kTicksPerQuarter / (60.0 * sample_rate_);
  const bool loop = snap_->loop && snap_->loop_end > snap_->loop_start;
  const double ls = snap_->loop_start, le = snap_->loop_end;
  for (int ti = 0; ti < int(snap_->tracks.size()); ++ti) {
    const SnapTrack& t = snap_->tracks[size_t(ti)];
    if (!t.audible) continue;
    // How far ahead of the transport this track's notes are found: early is ahead, late behind.
    double lead = -t.timing_ms * 0.001 * sample_rate_ * tps;
    if (loop) lead = std::max(-(le - ls) / 2, std::min((le - ls) / 2, lead));
    if (lead == 0) {
      schedule_track(ti, t0, t1, tps);
      continue;
    }
    double a = first_block_ && lead > 0 ? t0 : t0 + lead, b = t1 + lead;
    if (loop && lead > 0 && t0 < le && b > le) {
      // Early, near the loop's end: the notes just after the loop's start, ahead of the wrap.
      if (a < le) schedule_track(ti, a, le, tps);
      schedule_track(ti, ls + std::max(0.0, a - le), ls + (b - le), tps);
    } else if (loop && lead < 0 && looped_ && t0 >= ls && a < ls) {
      // Late, just after the wrap: the notes from the loop's end.
      schedule_track(ti, le - (ls - a), std::min(le, le - (ls - b)), tps);
      if (b > ls) schedule_track(ti, ls, b, tps);
    } else {
      if (lead < 0 && !looped_) a = std::max(a, started_at_);  // nothing from before the start
      if (a < b) schedule_track(ti, a, b, tps);
    }
  }
}

void Engine::schedule_track(int ti, double t0, double t1, double tps) {
  const SnapTrack& t = snap_->tracks[size_t(ti)];
  // Swing: the notes that play in [t0, t1) are those whose places, swung, fall there; each one's
  // end is swung too, so its length changes with it. The loop's ends stay put: a note swung past
  // the end plays at it, before the wrap, and none from before the start plays after it.
  const int swing = t.swing;
  const Tick unit = snap_->swing_unit;
  if (swing > kSwingStraight) {
    const bool loop = snap_->loop && snap_->loop_end > snap_->loop_start;
    auto fixed = [&](double x) { return loop && (x == double(snap_->loop_start) || x == double(snap_->loop_end)); };
    if (!fixed(t0)) t0 = unswing_tick(t0, swing, unit, snap_->bar_ticks);
    if (!fixed(t1)) t1 = unswing_tick(t1, swing, unit, snap_->bar_ticks);
    if (t1 <= t0) return;
  }
  for (const SnapPlacement& pl : t.placements) {
    if (pl.start >= t1) break;  // placements are sorted by start
    double a = std::max(t0, double(pl.start)), b = std::min(t1, double(pl.start + pl.length));
    if (a >= b) continue;
    // Into clip time, looping the clip.
    const double len = pl.clip->length;
    double la = std::fmod(a - pl.start + pl.offset, len), lb = la + (b - a);
    double segments[2][2] = {{la, std::min(lb, len)}, {0, lb - len}};
    for (int k = 0; k < 2; ++k) {
      const double* seg = segments[k];
      if (seg[1] <= seg[0]) continue;
      const auto& notes = pl.clip->notes;
      auto it = std::lower_bound(notes.begin(), notes.end(), seg[0],
                                 [](const Note& n, double s) { return n.start < s; });
      // The song position of clip time 0 in this segment.
      const double origin = k == 0 ? a - la : a + (len - la);
      for (; it != notes.end() && it->start < seg[1]; ++it) {
        if (swing <= kSwingStraight) {
          start_note(ti, *it, tps);
          continue;
        }
        const double at = origin + it->start;
        Note n = *it;
        const Tick bar = snap_->bar_ticks;
        n.length = Tick(std::lround(swing_tick(at + it->length, swing, unit, bar) - swing_tick(at, swing, unit, bar)));
        start_note(ti, n, tps);
      }
    }
  }
}

void Engine::release(Voice& v, uint64_t at) {
  v.gate = 0;
  v.settled = 0;
  v.released = at;
  if (v.instrument == InstrumentType::Macro) v.synth.note_off();
  v.env.gate_off();
}

void Engine::release_all() {
  for (auto& v : voices_)
    if (v->gate > 0) release(*v, clock_);
}

void Engine::render_sampler(Voice& v, float* l, float* r, int n) {
  const SampleData& s = *v.sample;
  const int last = s.frames - 1;
  for (int i = 0; i < n; ++i) {
    if (v.done) {
      l[i] = r[i] = 0;
      continue;
    }
    // Most of a sample is far from its ends, its loop points and its crossfade: there, a run of
    // frames needs none of the checks below. (Forwards only; the rest takes the careful way.)
    if (v.dir > 0 && v.pos >= 1 && v.pos >= v.begin) {
      double limit = v.loop == LoopMode::Off ? double(v.end) : double(v.loop_b);
      if (v.xfade > 0 && v.loop == LoopMode::Forward) limit = std::min(limit, double(v.loop_b - v.xfade));
      limit = std::min(limit, double(last - 2));
      // Frames whose read and whose step both stay short of the limit.
      int k = n - i;
      if (!(limit - v.pos >= v.inc * (k + 1))) {
        const double room = (limit - v.pos) / v.inc - 1;
        k = room > 0 ? int(std::min(room, double(k))) : 0;
      }
      if (k > 0) {
        render_sample_run(s.pcm.data(), s.channels, v.pos, v.inc, l + i, r + i, k);
        i += k - 1;
        continue;
      }
    }
    render_sampler_frame(v, l[i], r[i]);
  }
}

void Engine::render_sampler_frame(Voice& v, float& l, float& r) {
  const SampleData& s = *v.sample;
  const int last = s.frames - 1;
  auto at = [&](int i, int ch) { return s.at(std::max(0, std::min(last, i)), ch); };
  const bool mono = s.channels == 1;
  const int i0 = int(std::floor(v.pos));
  const float t = float(v.pos - i0);
  l = hermite4(at(i0 - 1, 0), at(i0, 0), at(i0 + 1, 0), at(i0 + 2, 0), t);
  r = mono ? l : hermite4(at(i0 - 1, 1), at(i0, 1), at(i0 + 1, 1), at(i0 + 2, 1), t);
  // A crossfaded loop: over its last `xfade` frames, the audio the same distance before the
  // loop's start fades in as the end fades out; at the end the loop's start carries on from it.
  if (v.xfade > 0 && v.loop == LoopMode::Forward && v.dir > 0 && v.pos >= v.loop_b - v.xfade && v.pos < v.loop_b) {
    const float x = float((v.pos - (v.loop_b - v.xfade)) / v.xfade);  // 0..1 across the fade
    float g_out, g_in;
    if (v.xfade_linear) g_out = 1 - x, g_in = x;
    else g_out = std::cos(x * 1.5707963f), g_in = std::sin(x * 1.5707963f);
    const int j0 = i0 - (v.loop_b - v.loop_a);
    const float pl = hermite4(at(j0 - 1, 0), at(j0, 0), at(j0 + 1, 0), at(j0 + 2, 0), t);
    const float pr = mono ? pl : hermite4(at(j0 - 1, 1), at(j0, 1), at(j0 + 1, 1), at(j0 + 2, 1), t);
    l = l * g_out + pl * g_in;
    r = r * g_out + pr * g_in;
  }
  v.pos += v.inc * v.dir;
  switch (v.loop) {
    case LoopMode::Off:
      if (v.pos >= v.end || v.pos < v.begin) v.done = true;
      break;
    case LoopMode::Forward: {
      const double len = v.loop_b - v.loop_a;
      if (v.dir > 0 && v.pos >= v.loop_b) v.pos -= len;
      if (v.dir < 0 && v.pos < v.loop_a) v.pos += len;
      break;
    }
    case LoopMode::PingPong:
      if (v.dir > 0 && v.pos >= v.loop_b) {
        v.pos = 2.0 * v.loop_b - v.pos;
        v.dir = -1;
      } else if (v.dir < 0 && v.pos < v.loop_a) {
        v.pos = 2.0 * v.loop_a - v.pos;
        v.dir = 1;
      }
      break;
  }
}

const SnapClip* Engine::lanes_at(int track, double tick, Tick& clip_tick) const {
  for (const SnapPlacement& pl : snap_->tracks[size_t(track)].placements) {
    if (pl.start > tick) break;
    if (tick >= pl.start + pl.length || pl.clip->lanes.empty()) continue;
    clip_tick = Tick(std::fmod(tick - pl.start + pl.offset, double(pl.clip->length)));
    return pl.clip;
  }
  return nullptr;
}

bool Engine::update_lanes(double tick, int row) {
  const int tracks = std::min(int(snap_->tracks.size()), kMaxTracks);
  const SnapClip* clips[kMaxTracks];
  Tick ticks[kMaxTracks] = {};
  for (int ti = 0; ti < tracks; ++ti) {
    clips[ti] = lanes_at(ti, tick, ticks[ti]);
    if (row > 0 && clips[ti] != lane_clips_[ti]) return false;
  }
  for (int ti = 0; ti < tracks; ++ti) {
    lane_clips_[ti] = clips[ti];
    const int held = lane_counts_[ti];
    lane_counts_[ti] = clips[ti] ? int(std::min(clips[ti]->lanes.size(), size_t(kMaxLanesPerClip))) : 0;
    for (int li = 0; li < lane_counts_[ti]; ++li) {
      const Lane& lane = clips[ti]->lanes[size_t(li)];
      const float value = lane.value_at(ticks[ti]);
      float& kept = lane_held_[ti][li];
      int& age = lane_ages_[ti][li];
      if (!batch_voices_ || li >= held || lane_ids_[ti][li] != lane.param || ++age >= kHoldGrids ||
          std::fabs(value - kept) > hold_tolerance(snap_->tracks[size_t(ti)], lane.param)) {
        kept = value;
        age = 0;
      }
      lane_ids_[ti][li] = lane.param;
      lane_values_[ti][li][row] = kept;
    }
  }
  return true;
}

namespace {
float lfo_value(LfoShape shape, float ph, float random) {
  switch (shape) {
    case LfoShape::Sine: return std::sin(6.2831853f * ph);
    case LfoShape::Triangle: return 1 - 4 * std::fabs(ph - 0.5f);
    case LfoShape::Saw: return 2 * ph - 1;
    case LfoShape::Square: return ph < 0.5f ? 1 : -1;
    case LfoShape::Random: return random;
  }
  return 0;
}
}  // namespace

float Engine::lfo_hz_now(const Modulator& m) const {
  return m.sync ? float(tempo() / 60.0 / lfo_sync_beats(m.rate, snap_->bar_beats)) : lfo_hz(m.rate);
}

void Engine::update_track_lfos(bool playing, double tick) {
  for (int ti = 0; ti < int(snap_->tracks.size()) && ti < kMaxTracks; ++ti) {
    const SnapTrack& t = snap_->tracks[size_t(ti)];
    for (int i = 0; i < kModulators; ++i) {
      const Modulator& m = t.mods[i];
      if (m.type != ModType::Lfo || m.retrigger) continue;
      float& ph = track_lfo_phase_[ti][i];
      const float before = ph;
      if (m.sync && playing) {  // where the song is in the cycle: lines up with the bars
        const double cycle = lfo_sync_beats(m.rate, snap_->bar_beats) * kTicksPerQuarter;
        ph = float(tick / cycle - std::floor(tick / cycle));
      } else {
        ph += lfo_steps_[ti][i];
        ph -= std::floor(ph);
      }
      if (ph < before) {  // a new cycle: a new random value
        rng_ = rng_ * 1664525u + 1013904223u;
        track_lfo_random_[ti][i] = (rng_ >> 8) / float(1 << 24) * 2 - 1;
      }
    }
  }
}

void Engine::update_modulators(Voice& v, const SnapTrack& t, uint64_t clock) {
  const float sr = float(sample_rate_);
  const float elapsed = float(clock - v.mod_started) / sr;
  for (int i = 0; i < kModulators; ++i) {
    const Modulator& m = t.mods[i];
    float out = 0;
    switch (m.type) {
      case ModType::Off:
        break;
      case ModType::Envelope: {
        const float a = env_seconds(m.attack), d = env_seconds(m.decay);
        out = elapsed < a ? elapsed / a : std::exp(-4.6f * (elapsed - a) / d);
        break;
      }
      case ModType::Lfo: {
        if (!m.retrigger && v.track >= 0 && v.track < kMaxTracks) {  // the track's, kept by update_track_lfos
          out = lfo_value(m.shape, track_lfo_phase_[v.track][i], track_lfo_random_[v.track][i]);
          break;
        }
        float& ph = v.mod_phase[i];
        ph += v.track < kMaxTracks ? lfo_steps_[v.track][i] : lfo_hz_now(m) * kSubBlock / sr;
        if (ph >= 1) {
          ph -= std::floor(ph);
          rng_ = rng_ * 1664525u + 1013904223u;
          v.mod_random[i] = (rng_ >> 8) / float(1 << 24) * 2 - 1;
        }
        out = lfo_value(m.shape, ph, v.mod_random[i]);
        break;
      }
      case ModType::Velocity:
        out = v.note.velocity / 127.0f;
        break;
      case ModType::KeyTrack:
        out = std::max(-1.0f, std::min(1.0f, (v.note.pitch - 60) / 48.0f));
        break;
    }
    if (!batch_voices_ || ++v.mod_age[i] >= kHoldGrids ||
        std::fabs(m.depth * (out - v.mod_out[i])) > hold_tolerance(t, m.dest)) {
      v.mod_out[i] = out;
      v.mod_age[i] = 0;
    }
  }
}

void Engine::refresh_lfo_steps() {
  for (int ti = 0; ti < int(snap_->tracks.size()) && ti < kMaxTracks; ++ti)
    for (int i = 0; i < kModulators; ++i) {
      const Modulator& m = snap_->tracks[size_t(ti)].mods[i];
      if (m.type == ModType::Lfo) lfo_steps_[ti][i] = lfo_hz_now(m) * kSubBlock / float(sample_rate_);
    }
}

bool Engine::voice_modulator_wraps() const {
  for (int k = 0; k < n_jobs_; ++k) {
    const Voice& v = *voices_[size_t(jobs_[size_t(k)])];
    const SnapTrack& t = snap_->tracks[size_t(v.track)];
    for (int i = 0; i < kModulators; ++i) {
      const Modulator& m = t.mods[i];
      if (m.type != ModType::Lfo || (!m.retrigger && v.track < kMaxTracks)) continue;
      const float step = v.track < kMaxTracks ? lfo_steps_[v.track][i] : lfo_hz_now(m) * kSubBlock / float(sample_rate_);
      if (v.mod_phase[i] + step >= 1) return true;
    }
  }
  return false;
}

void Engine::store_modulators(int vi, int row) {
  const Voice& v = *voices_[size_t(vi)];
  std::copy(std::begin(v.mod_out), std::end(v.mod_out),
            mod_rows_.begin() + (std::ptrdiff_t(vi) * kSpanRows + row) * kModulators);
}

int Engine::prepare_rows(int grids, bool playing, double tps) {
  mix_moves_ = false;
  if (!moving_ || grids <= 1) return grids;
  grids = std::min(grids, kSpanRows);
  for (int k = 0; k < n_jobs_; ++k) store_modulators(jobs_[size_t(k)], 0);
  int row = 1;
  for (; row < grids; ++row) {
    if (voice_modulator_wraps()) break;
    const uint64_t end = clock_ + uint64_t(row + 1) * kSubBlock;
    const double tick = playing ? anchor_tick_ + double(end - anchor_clock_) * tps : tick_;
    if (playing && !update_lanes(tick, row)) break;
    update_track_lfos(playing, tick);
    for (int k = 0; k < n_jobs_; ++k) {
      Voice& v = *voices_[size_t(jobs_[size_t(k)])];
      update_modulators(v, snap_->tracks[size_t(v.track)], clock_ + uint64_t(row) * kSubBlock);
      store_modulators(jobs_[size_t(k)], row);
    }
  }
  for (int ti = 0; ti < int(snap_->tracks.size()) && ti < kMaxTracks; ++ti)
    for (int li = 0; li < lane_counts_[ti]; ++li) {
      if (lane_ids_[ti][li] < 300) continue;
      const float* values = lane_values_[ti][li];
      mix_moves_ = mix_moves_ || std::any_of(values + 1, values + row, [&](float x) { return x != values[0]; });
    }
  return row;
}

int Engine::steady_until(int vi, int row) const {
  const int track = voices_[size_t(vi)]->track;
  if (!moving_ || batch_size_ == 1 || track < 0) return batch_size_;
  const Modulator* mods = snap_->tracks[size_t(track)].mods;
  const float* outs = mod_rows_.data() + size_t(vi) * kSpanRows * kModulators;
  const int lanes = track < kMaxTracks ? lane_counts_[track] : 0;
  for (int next = row + 1; next < batch_size_; ++next) {
    for (int li = 0; li < lanes; ++li)
      if (shapes_voice(lane_ids_[track][li]) &&
          lane_values_[track][li][next] != lane_values_[track][li][row]) return next;
    for (int m = 0; m < kModulators; ++m)
      if (mods[m].type != ModType::Off && mods[m].dest != kParamNone &&
          outs[next * kModulators + m] != outs[row * kModulators + m]) return next;
  }
  return batch_size_;
}

bool Engine::timbre_moves_only(int track) const {
  auto timbre = [](ParamId id) { return !shapes_voice(id) || (id >= kParamHarmonics && id <= kParamPitch); };
  const Modulator* mods = snap_->tracks[size_t(track)].mods;
  return (track >= kMaxTracks || std::all_of(lane_ids_[track], lane_ids_[track] + lane_counts_[track], timbre)) &&
         std::all_of(mods, mods + kModulators, [&](const Modulator& m) {
           return m.type == ModType::Off || m.dest == kParamNone || timbre(m.dest);
         });
}

bool Engine::mixer_moves(int track) const {
  return batch_size_ > 1 && track < kMaxTracks &&
         std::any_of(lane_ids_[track], lane_ids_[track] + lane_counts_[track],
                     [](ParamId id) { return id >= kParamLevel && id <= kParamSendReverb; });
}

void Engine::set_mix(int row) {
  mix_ = snap_->mix;
  for (int ti = 0; ti < int(snap_->tracks.size()) && ti < kMaxTracks; ++ti)
    for (int li = 0; li < lane_counts_[ti]; ++li) {
      const ParamId id = lane_ids_[ti][li];
      if (id >= 300) mix_.set(id, lane_values_[ti][li][row]);
    }
}

Engine::TrackMix Engine::track_mix(int track, int row) const {
  const SnapTrack& t = snap_->tracks[size_t(track)];
  TrackMix mix{t.level, t.pan, t.send_chorus, t.send_delay, t.send_reverb};
  for (int li = 0; track < kMaxTracks && li < lane_counts_[track]; ++li) {
    const float value = lane_values_[track][li][row];
    switch (lane_ids_[track][li]) {
      case kParamLevel: mix.level = value; break;
      case kParamPan: mix.pan = value; break;
      case kParamSendChorus: mix.send_c = value; break;
      case kParamSendDelay: mix.send_d = value; break;
      case kParamSendReverb: mix.send_r = value; break;
      default: break;
    }
  }
  return mix;
}

#ifdef TWILL_VITA_NEON
struct PreMixed {
  const float* samples;
  float peak() const {
    auto p = vdupq_n_f32(0);
    for (int i = 0; i < 2 * Engine::kSubBlock; i += 4) p = vmaxq_f32(p, vabsq_f32(vld1q_f32(samples + i)));
    return neon::maximum(p);
  }
  void write(float* out, int n) const { std::memcpy(out, samples, sizeof(float) * 2 * size_t(n)); }
  void write_segment(float* out, int start, int n) const {
    std::memcpy(out, samples + 2 * start, sizeof(float) * 2 * size_t(n));
  }
};

void Engine::render_mix_tile(int tile, int start, int end) {
  float local_peaks[kMaxTracks] = {};
  int count = 0;
  auto mix_grid = [&](int b, auto&& add) {
    for (int k = 0; k < n_jobs_; ++k) {
      const auto& vo = job_out_[size_t(k) * batch_size_ + b];
      if (vo.tl < 0) continue;
      add(vo);
      local_peaks[vo.tl] = std::max(local_peaks[vo.tl], vo.meter);
      ++count;
    }
  };
  for (int b = start; b < end; ++b) {
    neon::Mixer<kSubBlock> sum;
    if (wet_out_) {
      const int at = 2 * (wet_pos_ + b * kSubBlock);
      float* buses[kEffectLanes];
      for (int e = 0; e < kEffectLanes; ++e) {
        buses[e] = deferred_effects_->lanes[e].send + at;
        std::fill_n(buses[e], 2 * kSubBlock, 0.0f);
      }
      mix_grid(b, [&](const VoiceOut& vo) {
        sum.add(vo, kSubBlock, buses[kChorusLane], buses[kDelayLane], buses[kReverbLane]);
      });
      sum.write(wet_out_ + at, kSubBlock);
    } else {
      mix_grid(b, [&](const VoiceOut& vo) { sum.add_dry(vo); });
      parallel_mix_peaks_[size_t(b)] = sum.write_peak(parallel_mix_.data() + size_t(b) * 2 * kSubBlock);
    }
  }
  float* dst = parallel_tile_peaks_.data() + size_t(tile) * kMaxTracks;
  std::copy(local_peaks, local_peaks + kMaxTracks, dst);
  parallel_tile_active_[size_t(tile)] = count;
}

void Engine::collect_mix_tiles(float* peaks, int& active) {
  for (int tile = 0; tile < mix_tiles(); ++tile) {
    const float* tp = parallel_tile_peaks_.data() + size_t(tile) * kMaxTracks;
    for (int t = 0; t < kMaxTracks; ++t) peaks[t] = std::max(peaks[t], tp[t]);
    active += parallel_tile_active_[size_t(tile)];
  }
}

bool Engine::span_sends() const {
  for (int k = 0; k < n_jobs_; ++k) {
    const VoiceOut* rows = &job_out_[size_t(k) * batch_size_];
    const int checked = rows->tl < 0 || mixer_moves(rows->tl) ? batch_size_ : 1;
    if (std::any_of(rows, rows + checked, [](const VoiceOut& row) { return row.tl >= 0 && row.sends; })) return true;
  }
  return false;
}

bool Engine::mix_wet_span(float* out, int pos, float* peaks, int& active) {
  if (batch_size_ < 8 || n_jobs_ == 0) return false;
  const bool wet = deferred_grids_ > 0 || effects_->sounding(nullptr, nullptr, nullptr, 0) > 0;
  if (!wet && !span_sends()) return false;
  wet_out_ = out;
  wet_pos_ = pos;
  perf::add(perf::kWetMixDispatches);
  dispatch_batch(BatchPhase::Mix);
  wet_out_ = nullptr;
  collect_mix_tiles(peaks, active);
  return true;
}

void Engine::run_effects() {
  const float bpm = float(tempo());
  for (;;) {
    const int effect = next_effect_.fetch_add(1, std::memory_order_relaxed);
    if (effect >= kEffectLanes) return;
    EffectLane& lane = deferred_effects_->lanes[effect];
    for (int g = 0; g < deferred_grids_; ++g) {
      const DeferredGrid& grid = deferred_effects_->grids[g];
      const float* in = lane.send + 2 * grid.pos;
      float* wet = lane.wet + 2 * grid.pos;
      std::fill_n(wet, 2 * grid.frames, -0.0f);
      if (effect == kReverbLane) lane.played[g] = effects_->add_reverb(grid.mix, in, wet, grid.frames);
      else if (effect == kDelayLane)
        lane.played[g] = effects_->add_delay(grid.mix, bpm, in, wet, grid.frames, snap_->bar_beats);
      else lane.played[g] = effects_->add_chorus(grid.mix, in, wet, grid.frames);
    }
  }
}

void Engine::finish_effects(float* out, float& master_peak) {
  EffectLane* lanes = deferred_effects_->lanes;
  const DeferredGrid* grids = deferred_effects_->grids;
  const DeferredGrid& last = grids[deferred_grids_ - 1];
  const int start = grids[0].pos;
  const int sounding = effects_->sounding(lanes[kChorusLane].send + 2 * start, lanes[kDelayLane].send + 2 * start,
                                          lanes[kReverbLane].send + 2 * start, last.pos + last.frames - start);
  next_effect_.store(0, std::memory_order_relaxed);
  if (sounding > 1) {
    perf::add(perf::kEffectDispatches);
    dispatch_batch(BatchPhase::Effects);
  } else {
    run_effects();
  }
  for (int g = 0; g < deferred_grids_; ++g) {
    const int at = 2 * grids[g].pos;
    auto wet = [&](int effect) { return lanes[effect].played[g] ? lanes[effect].wet + at : nullptr; };
    mix_ = grids[g].mix;
    Effects::add_returns(wet(kChorusLane), wet(kDelayLane), wet(kReverbLane), out + at, grids[g].frames);
    finish_master(out + at, grids[g].frames, master_peak);
  }
  deferred_grids_ = 0;
}

bool Engine::mix_dry_span(float* out, float* peaks, float& master_peak, int& active) {
  if (pending_count_ || snap_->midi_clock_out || preview_ || master_bypass_ || mix_moves_) return false;
  for (int ti = 0; ti < int(snap_->tracks.size()) && ti < kMaxTracks; ++ti)
    if (lane_counts_[ti] && snap_->tracks[size_t(ti)].instrument == InstrumentType::MidiOut) return false;
  if (span_sends()) return false;
  if (!effects_->advance_dry(mix_, float(tempo()), snap_->bar_beats, kSubBlock, batch_size_)) return false;
  const int lanes = 1 + int(workers_.size());
  const bool parallel = mix_parallel_ok_ && lanes > 1 && batch_size_ >= 8 &&
                        in_callback_.load(std::memory_order_relaxed) &&
                        parallel_mix_.size() >= size_t(batch_size_) * 2 * kSubBlock;
  if (parallel) {
    dispatch_batch(BatchPhase::Mix);
    collect_mix_tiles(peaks, active);
    auto high = vdupq_n_f32(master_peak);
    const float boost = output_boost_.load(std::memory_order_relaxed);
    if (!effects_->dry_fast_span(mix_, parallel_mix_.data(), parallel_mix_peaks_.data(), batch_size_, kSubBlock,
                                 out, boost, high)) {
      for (int j = 0; j < batch_size_; ++j) {
        PreMixed sum{parallel_mix_.data() + size_t(j) * 2 * kSubBlock};
        effects_->dry_out<kSubBlock>(mix_, sum, out, boost, high);
        out += 2 * kSubBlock;
      }
    }
    master_peak = neon::maximum(high);
    return true;
  }
  auto high = vdupq_n_f32(master_peak);
  for (int j = 0; j < batch_size_; ++j) {
    neon::Mixer<kSubBlock> sum;
    for (int k = 0; k < n_jobs_; ++k) {
      const auto& vo = job_out_[k * batch_size_ + j];
      if (vo.tl < 0) continue;
      sum.add_dry(vo);
      peaks[vo.tl] = std::max(peaks[vo.tl], vo.meter);
      ++active;
    }
    effects_->dry_out<kSubBlock>(mix_, sum, out, output_boost_.load(std::memory_order_relaxed), high);
    out += 2 * kSubBlock;
  }
  master_peak = neon::maximum(high);
  return true;
}

void Engine::pack_groups() {
  int indices[kGroupSlots], count = 0;
  bool used[kGroupSlots]{};
  for (int i = 0; i < n_jobs_; ++i) {
    auto& v = *voices_[jobs_[i]];
    if (v.instrument != InstrumentType::Macro || v.asleep || v.cut_left || v.note.num_locks ||
        v.glide_note != v.pitch_target || v.fade_per_block < 1 || !v.synth.aligned()) continue;
    const auto& p = prepared_[size_t(jobs_[i])];
    if (p.macro.engine == 13 && p.macro.output == MacroOutput::Main && p.tone.amp_mode == 0 &&
        (timbre_moves_only(v.track) || steady_until(jobs_[i], 0) == batch_size_))
      indices[count++] = i;
  }
  if (count < 3) return;
  for (int k = 0; count - k >= 3;) {
    auto& group = groups_[grouped_++];
    group.count = count - k == 6 ? 3 : std::min(4, count - k);
    for (int i = 0; i < group.count; ++i) {
      group.first[i] = indices[k++];
      used[group.first[i]] = true;
    }
  }
  for (int i = n_jobs_ - 1; i >= 0; --i) {
    if (used[i]) continue;
    auto& group = groups_[grouped_++];
    group.count = 1;
    group.first[0] = i;
  }
}

#endif

void Engine::render_task(int k, int n, bool gs, bool ge, float glide) {
#ifndef TWILL_VITA_NEON
  render_span(k, n, gs, ge, glide);
#else
  if (!grouped_) return render_span(k, n, gs, ge, glide);
  const auto& group = groups_[k];
  if (group.count == 1) return render_span(group.first[0], n, gs, ge, glide);
  plaits::WaveGroup waves;
  Voice* active[4];
  PlaitsVoice* synth[4];
  MacroParams* params[4];
  constexpr int kRun = PlaitsVoice::kWaveBlocks;
  float gl[4], gr[4], peak[kRun][4], *left[kRun][4], *right[kRun][4];
  TrackMix mix[4];
  int next[4];
  auto set_gains = [&](int i, int row) {
    const Voice& v = *active[i];
    mix[i] = track_mix(v.track, row);
    gl[i] = std::cos((mix[i].pan + 1) * 0.785398f) * (mix[i].level * v.gain);
    gr[i] = std::sin((mix[i].pan + 1) * 0.785398f) * (mix[i].level * v.gain);
  };
  auto set_params = [&](int i, int row) {
    Voice& v = *active[i];
    const int vi = jobs_[group.first[i]];
    const PreparedVoice& pc = prepared_[size_t(vi)];
    if (pc.filter_valid) v.tone.apply(pc.filter, pc.tone);
    else v.tone.set(pc.tone, float(sample_rate_));
    v.params = prepared_macro_params(vi, v.glide_note + pc.pitch_offset);
    v.params.level = v.params.envelope = 1;
    v.params.arp_step = float(60.0 * sample_rate_ /(tempo() * arp_steps_per_beat(pc.macro.arp_rate)));
    next[i] = steady_until(vi, row);
  };
  auto unmodulated = [&] {
    return std::all_of(params, params + group.count, [](const MacroParams* p) {
      return p->fm_amount == 0 && p->timbre_amount == 0 && p->morph_amount == 0;
    });
  };
  for (int i = 0; i < group.count; ++i) {
    auto& v = *voices_[size_t(jobs_[group.first[i]])];
    active[i] = &v;
    synth[i] = &v.synth;
    params[i] = &v.params;
    set_gains(i, 0);
    set_params(i, 0);
  }
  waves.unmodulated = unmodulated();
  bool mix_moves = false;
  for (int i = 0; i < group.count; ++i) mix_moves |= mixer_moves(active[i]->track);
  int j = 0;
  while (j < batch_size_) {
    bool moved = false;
    for (int i = 0; i < group.count; ++i) {
      if (j > 0 && mixer_moves(active[i]->track)) set_gains(i, j);
      if (j == next[i]) {
        prepare_controls(jobs_[group.first[i]], *active[i], snap_->tracks[size_t(active[i]->track)], gs, glide, j);
        set_params(i, j);
        moved = true;
      }
    }
    int grids = mix_moves || j == 0 || moved ? 1 : std::min(kRun, batch_size_ - j);
    for (int i = 0; i < group.count; ++i) {
      if (next[i] > j) grids = std::min(grids, next[i] - j);
      if (active[i]->gate > 0) grids = int(std::min<int64_t>(grids, (active[i]->gate + n - 1) / n));
    }
    if (moved) {
      waves.unmodulated = unmodulated();
      waves.cached = false;
    }
    ToneStage* stages[4];
    bool shapes = false;
    for (int i = 0; i < group.count; ++i) {
      stages[i] = &active[i]->tone;
      shapes |= stages[i]->active();
    }
    for (int g = 0; g < grids; ++g)
      for (int i = 0; i < group.count; ++i) {
        auto& o = job_out_[group.first[i] * batch_size_ + j + g];
        left[g][i] = o.l;
        right[g][i] = o.r;
      }
    std::optional<ToneLanes> tone;
    if (shapes) tone.emplace(stages, group.count);
    if (moved || j == 0 ||
        !PlaitsVoice::run_group(waves, synth, group.count, grids, gl, gr, left, right, peak, tone ? &*tone : nullptr)) {
      grids = 1;
      PlaitsVoice::render_group(waves, synth, params, group.count, gl, gr, left, right, peak,
                                j != 0 && !moved, tone ? &*tone : nullptr);
    }
    bool retired = false;
    for (int i = 0; i < group.count; ++i) {
      auto& v = *active[i];
      const int track = v.track < kMaxTracks ? v.track : 0;
      const PreparedVoice& pc = prepared_[size_t(jobs_[group.first[i]])];
      int g = 0;
      for (; g < grids && v.track >= 0 && !v.asleep; ++g) {
        auto& o = job_out_[group.first[i] * batch_size_ + j + g];
        o.tl = track;
        o.send_c = std::min(1.0f, mix[i].send_c + v.send_add[0]);
        o.send_d = std::min(1.0f, mix[i].send_d + v.send_add[1]);
        o.send_r = std::min(1.0f, mix[i].send_r + v.send_add[2]);
        o.sends = o.send_c || o.send_d || o.send_r;
        o.meter = std::max(std::fabs(peak[g][i] * gl[i]), std::fabs(peak[g][i] * gr[i]));
        v.last_peak = std::max(peak[g][i], v.block_peak);
        v.block_peak = 0;
        const uint64_t at = clock_ + uint64_t((j + g) * n);
        if (near_silent(v, v.last_peak)) watch_residue(v, o, gl[i] + gr[i], n, true);
        finish_grid(v, pc, v.last_peak, n, at);
      }
      for (; g < grids; ++g) {
        job_out_[group.first[i] * batch_size_ + j + g].tl = -1;
        if (v.track < 0 || v.gate <= 0) continue;
        v.gate -= n;
        if (v.gate <= 0) release(v, clock_ + uint64_t((j + g) * n));
      }
      retired |= v.track < 0 || v.asleep;
    }
    j += grids;
    if (retired) break;
  }
  if (j == batch_size_) return;
  for (int i = 0; i < group.count; ++i) {
    int index = group.first[i];
    if (active[i]->track >= 0) render_span(index, n, gs, ge, glide, j);
    else for (int h = j; h < batch_size_; ++h) job_out_[index * batch_size_ + h].tl = -1;
  }
#endif
}

bool Engine::decayed(const Voice& v, const PreparedVoice& pc, bool ending, float limit) const {
  const SnapTrack& t = snap_->tracks[size_t(v.track)];
  const bool uses_adsr = v.instrument != InstrumentType::Macro || pc.tone.amp_mode == 1;
  float ceiling = (uses_adsr ? v.env.loudest_level() : v.synth.loudest_gate_gain()) * v.gain * t.loudest_level * post_gain_;
  const float drive = ending && t.drive_moves ? 1 : pc.tone.drive;
  if (drive > 0.001f) ceiling *= 1 + 9 * drive;
  if (pc.tone.filter != FilterType::Off) {
    if (ending && t.resonance_moves) ceiling *= kHighestResonanceGain;
    else if (pc.filter.svf.r > 0) ceiling *= std::max(1.0f, 1 / pc.filter.svf.r);
  }
  return ceiling <= limit;
}

__attribute__((noinline)) void Engine::watch_residue(Voice& v, const VoiceOut& out, float gain, int n, bool grid_start) {
  if (grid_start) v.block_low = FLT_MAX, v.block_high = -FLT_MAX;
  if (v.instrument != InstrumentType::Macro) return;
  if (gain <= 0) {
    v.block_low = -FLT_MAX, v.block_high = FLT_MAX;
    return;
  }
  for (int i = 0; i < n; ++i) {
    const float mono = (out.l[i] + out.r[i]) / gain;
    v.block_low = std::min(v.block_low, mono);
    v.block_high = std::max(v.block_high, mono);
  }
}

__attribute__((noinline)) bool Engine::leftover(Voice& v, const PreparedVoice& pc, float gain) const {
  const float low = std::min(v.residue_low, v.block_low), high = std::max(v.residue_high, v.block_high);
  const bool holds = low <= high && (high - low) * gain < kFaintestCut;
  v.residue_low = holds ? low : v.block_low;
  v.residue_high = holds ? high : v.block_high;
  return holds || (decayed(v, pc, true, kFaintestCut) && ringing(v) * gain <= kFaintestCut);
}

float Engine::drive_gain(const Voice& v) const {
  return snap_->tracks[size_t(v.track)].drive_moves ? kFullDriveGain : v.tone.quiet_gain();
}

float Engine::ringing(Voice& v) const {
  return v.tone.ringing(v.instrument == InstrumentType::Sampler ? v.sample->channels : 1) * drive_gain(v);
}

float Engine::resonance_gain(const Voice& v) const {
  const bool sweeps = snap_->tracks[size_t(v.track)].resonance_moves && v.tone.resonates();
  return sweeps ? kHighestResonanceGain : v.tone.resonance_gain();
}

float Engine::envelope_floor(const Voice& v) const {
  if (!v.env.releasing()) return envelope_floor_;
  const SnapTrack& t = snap_->tracks[size_t(v.track)];
  const float boost = drive_gain(v) * resonance_gain(v);
  if (boost <= 1) return envelope_floor_;
  return std::min(envelope_floor_, Adsr::kSilence / (v.gain * t.loudest_level * post_gain_ * boost));
}

bool Engine::envelope_over(Voice& v, float gain) const {
  bool decay_over = false;
  if (v.fade_per_block < 1) {
    const float resonance = snap_->tracks[size_t(v.track)].anything_moves ? resonance_gain(v) : 1;
    decay_over = v.fade * drive_gain(v) * resonance * gain < Adsr::kSilence;
  }
  return (decay_over || v.env.idle()) && ringing(v) * gain < kInaudibleLevel;
}

void Engine::finish_grid(Voice& v, const PreparedVoice& pc, float peak, int n, uint64_t at) {
  const SnapTrack& t = snap_->tracks[size_t(v.track)];
  const float level = peak * v.gain * t.loudest_level;
  bool inaudible = level * excess_gain_ < kInaudibleLevel;
  if (near_silent(v, peak)) inaudible |= leftover(v, pc, v.gain * t.loudest_level * post_gain_);
  else v.residue_low = FLT_MAX, v.residue_high = -FLT_MAX;
  v.settled = inaudible ? v.settled + 1 : 0;
  const bool uses_adsr = v.instrument != InstrumentType::Macro || pc.tone.amp_mode == 1;
  const bool faded = uses_adsr && envelope_over(v, v.gain * t.loudest_level * post_gain_);
  if (v.gate > 0) {
    v.gate -= n;
    if (v.gate <= 0) release(v, at);
    else if (v.one_shot && faded) v.track = -1;
    else if (v.instrument == InstrumentType::Macro) v.asleep = v.settled > settle_blocks_ && decayed(v, pc, false, kDecayedCeiling);
    return;
  }
  const bool faint = level * post_gain_ < kFaintestCut && (uses_adsr || peak < kQuietLevel);
  v.quiet = inaudible || faint ? v.quiet + 1 : 0;
  bool finished = v.settled > settle_blocks_ && decayed(v, pc, true, kDecayedCeiling);
  if (uses_adsr) {
    finished |= faded || (v.instrument == InstrumentType::Sampler && v.done);
    finished |= v.quiet > settle_blocks_ && v.env.level() < Adsr::kSilence && !t.anything_moves;
  } else {
    finished |= v.quiet > quiet_blocks_;
  }
  if (finished || (!uses_adsr && at - v.released > ring_samples_)) v.track = -1;
}

void Engine::render_span(int k, int n, bool grid_start, bool grid_end, float glide_step, int start) {
  const int vi = jobs_[k];
  const Voice& v = *voices_[size_t(vi)];
  for (int from = start; from < batch_size_;) {
    const int until = steady_until(vi, from);
    if (moving_ && from > 0 && v.track >= 0)
      prepare_controls(vi, v, snap_->tracks[size_t(v.track)], grid_start, glide_step, from);
    render_steady(k, n, grid_start, grid_end, glide_step, from, until, moving_ ? from : 0);
    from = until;
  }
}

void Engine::render_steady(int k, int n, bool grid_start, bool grid_end, float glide_step, int start, int limit,
                           int origin) {
  const int vi = jobs_[k];
  Voice& v = *voices_[size_t(vi)];
  if (v.track < 0) {
    for (int j = start; j < limit; ++j) job_out_[k * batch_size_ + j].tl = -1;
    return;
  }
  float main[kSubBlock], aux[kSubBlock], vl[kSubBlock], vr[kSubBlock];
  const int tl = v.track < kMaxTracks ? v.track : 0;
  const PreparedVoice& pc = prepared_[size_t(vi)];
  const MacroSettings& macro = pc.macro;
  const ToneSettings& tone = pc.tone;
  const float pitch_offset = pc.pitch_offset;
  TrackMix mix{};
  float send_c = 0, send_d = 0, send_r = 0, gl = 0, gr = 0;
  auto set_gains = [&](int row) {
    mix = track_mix(v.track, row);
    // A kit drum's own sends on top (zero for every other voice).
    send_c = std::min(1.0f, mix.send_c + v.send_add[0]);
    send_d = std::min(1.0f, mix.send_d + v.send_add[1]);
    send_r = std::min(1.0f, mix.send_r + v.send_add[2]);
    // Mix. The macro oscillator is mono: equal-power pan. Samples are stereo: balance, plus
    // the kit slot's own pan.
    if (v.instrument != InstrumentType::Sampler) {
      const float pan_arg = (mix.pan + 1) * 0.785398f;
      if (!v.pan_cache_valid || pan_arg != v.pan_cache_arg) {
        v.pan_cache_arg = pan_arg;
        v.pan_cache_cos = std::cos(pan_arg);
        v.pan_cache_sin = std::sin(pan_arg);
        v.pan_cache_valid = true;
      }
      gl = v.pan_cache_cos;
      gr = v.pan_cache_sin;
    } else {
      const float pan = std::max(-1.0f, std::min(1.0f, mix.pan + v.pan));
      gl = pan > 0 ? 1 - pan : 1;
      gr = pan < 0 ? 1 + pan : 1;
    }
    gl *= mix.level * v.gain;
    gr *= mix.level * v.gain;
  };
  const int first = start;
  set_gains(first);
  const bool gains_move = mixer_moves(v.track);
  const int model = macro.engine;
  if (grid_start && grid_end && v.instrument == InstrumentType::Macro && v.synth.aligned() &&
      macro.output == MacroOutput::Main && tone.amp_mode == 0 &&
#ifndef TWILL_VITA_NEON
      tone.filter == FilterType::Off && tone.drive <= 0.001f &&
#endif
      !v.asleep && !v.cut_left && v.fade_per_block >= 1 && v.glide_note == v.pitch_target &&
      model != 7 && model != 15) {
    if (pc.filter_valid) v.tone.apply(pc.filter, tone);
    else v.tone.set(tone, float(sample_rate_));
    v.params = prepared_macro_params(vi, v.glide_note + pitch_offset);
    v.params.level = 1;
    v.params.envelope = 1;
    v.params.arp_step = float(60.0 * sample_rate_ /(tempo() * arp_steps_per_beat(macro.arp_rate)));
    PluckSpanBatch batch;
    if (v.track < 0) {
      for (int j = start; j < limit; ++j) job_out_[k * batch_size_ + j].tl = -1;
      return;
    }
    batch.render_span_ranged(v.synth, v.params, model, v, start, limit, n, clock_, main, origin,
                      [&](int j, uint64_t voice_clock, const PluckGridBatch::Input&, const float* mono) {
      if (gains_move && j > first) set_gains(j);
      VoiceOut& out = job_out_[k * batch_size_ + j];
      float peak = 0;
#ifdef TWILL_VITA_NEON
      if (mono == main && v.tone.active()) v.tone.process_mono(main, kSubBlock);
      neon::pan<true>(mono, mono, gl, gr, out.l, out.r, kSubBlock, peak);
#else
      for (int i = 0; i < kSubBlock; ++i) {
        out.l[i] = main[i] * gl;
        out.r[i] = main[i] * gr;
        peak = std::max(peak, std::fabs(main[i]));
      }
#endif
      out.tl = tl;
      out.sends = send_c != 0 || send_d != 0 || send_r != 0;
      out.send_c = send_c, out.send_d = send_d, out.send_r = send_r;
      out.meter = std::max(std::fabs(peak * gl), std::fabs(peak * gr));
      v.last_peak = std::max(peak, v.block_peak);
      v.block_peak = 0;
      if (near_silent(v, v.last_peak)) watch_residue(v, out, gl + gr, n, true);
      finish_grid(v, pc, v.last_peak, n, voice_clock);
      start = j + 1;
      return v.track >= 0 && !v.asleep;
    }, &v.tone);
  }
  for (int j = start; j < limit; ++j) {
    VoiceOut& out = job_out_[k * batch_size_ + j];
    if (v.track < 0) {
      out.tl = -1;
      continue;
    }
    if (gains_move && j > first) set_gains(j);
    const uint64_t voice_clock = clock_ + uint64_t(j * n);
    if (v.asleep && (v.cut_left > 0 || !grid_start ||
                     (v.gate > 0 && decayed(v, pc, false, kDecayedCeiling) && v.params.engine == macro.engine))) {
      out.tl = -1;
      v.last_peak = 0;
      if (v.cut_left > 0) {
        v.track = -1;
        continue;
      }
      if (grid_start) {
        v.glide_note += (v.pitch_target - v.glide_note) * glide_step;
        if (tone.amp_mode == 1) v.env.advance(tone, kSubBlock, float(sample_rate_), envelope_floor(v));
      }
      if (v.gate > 0) {
        v.gate -= n;
        if (v.gate <= 0) release(v, voice_clock);
      }
      continue;
    }
    if (v.asleep) {
      v.asleep = false;
      v.settled = 0;
    }
    if (grid_start) {
      if (pc.filter_valid) v.tone.apply(pc.filter, tone);
      else v.tone.set(tone, float(sample_rate_));
    }
    float env_from = 1, env_to = 1;
    const bool use_adsr = v.instrument != InstrumentType::Macro || tone.amp_mode == 1;
    if (use_adsr && grid_start) {
      env_from = v.env.advance(tone, kSubBlock, float(sample_rate_), envelope_floor(v));
      env_to = v.env.level();
    } else if (use_adsr) {
      env_from = env_to = v.env.level();
    }
    if (v.fade_per_block < 1) {  // a kit slot's decay, on top of the envelope
      env_from *= v.fade;
      if (grid_start) v.fade *= v.fade_per_block;
      env_to *= v.fade;
    }

    if (v.instrument == InstrumentType::Macro) {
      if (grid_start) v.glide_note += (v.pitch_target - v.glide_note) * glide_step;
      MacroParams p = prepared_macro_params(vi, v.glide_note + pitch_offset);
      // With the ADSR in charge the low-pass gate stays open and the envelope is applied here, as
      // a plain amplifier: the gate's own slow closing would otherwise smooth the envelope away
      // (a retriggered note's attack, for one, would be inaudible).
      p.level = 1;
      p.envelope = env_to;  // what the FM, timbre and morph amounts follow
      p.arp_step = float(60.0 * sample_rate_ /(tempo() * arp_steps_per_beat(macro.arp_rate)));
      v.params = p;
      const bool main_only = macro.output == MacroOutput::Main;
      v.synth.render(p, main, main_only ? nullptr : aux, n);
#ifdef TWILL_VITA_NEON
      if (model == 19 && v.instrument == InstrumentType::Macro && grid_end)
        PluckGridBatch::record_scalar_unsupported();
      if (main_only) {
        std::copy(main, main + n, vl);
        std::copy(main, main + n, vr);
        if (use_adsr) neon::scale(vl, vr, n, env_from, env_to);
      } else
#endif
      for (int i = 0; i < n; ++i) {
        const float x = main_only ? main[i]
                        : macro.output == MacroOutput::Aux ? aux[i]
                                                            : 0.5f * (main[i] + aux[i]);
        const float e = use_adsr ? env_from + (env_to - env_from) * float(i + 1) / float(n) : 1.0f;
        vl[i] = vr[i] = x * e;
      }
    } else if (v.instrument == InstrumentType::Wave) {
      if (grid_start) v.glide_note += (v.pitch_target - v.glide_note) * glide_step;
      const float note = v.glide_note + pitch_offset;
      if (note != v.wave_note) {
        v.wave_note = note;
        v.wave_step = wave_step(note, float(sample_rate_));
      }
      render_wave(snap_->tracks[size_t(v.track)].wave, v.wave_phase, v.wave_step, main, n);
      const float step = (env_to - env_from) / float(n);
      for (int i = 0; i < n; ++i) vl[i] = vr[i] = main[i] * (env_from + step * float(i + 1));
    } else {
      v.inc = v.base_inc * (pitch_offset != 0 ? std::exp2(pitch_offset / 12.0) : 1.0);
      render_sampler(v, vl, vr, n);
      // The envelope, ramped across the block.
#ifdef TWILL_VITA_NEON
      neon::scale(vl, vr, n, env_from, env_to);
#else
      if (env_from == env_to) {
        for (int i = 0; i < n; ++i) vl[i] *= env_to, vr[i] *= env_to;
      } else {
        const float step = (env_to - env_from) / float(n);
        for (int i = 0; i < n; ++i) {
          const float e = env_from + step * float(i + 1);
          vl[i] *= e;
          vr[i] *= e;
        }
      }
#endif
    }
#ifdef TWILL_VITA_NEON
    if (v.tone.active() && (v.instrument != InstrumentType::Sampler || v.sample->channels == 1)) {
      v.tone.process_mono(vl, n);
      std::copy(vl, vl + n, vr);
    } else
#endif
    v.tone.process(vl, vr, n);
    bool cut_done = false;
    if (v.cut_left > 0) {  // cut off for a new note: a straight fade to silence
      for (int i = 0; i < n; ++i) {
        const float g = float(std::max(0, v.cut_left - i - 1)) / float(cut_samples_);
        vl[i] *= g;
        vr[i] *= g;
      }
      v.cut_left = std::max(0, v.cut_left - n);
      cut_done = v.cut_left == 0;
    }

    float& peak = v.block_peak;
    float meter = 0;
    out.tl = tl;
    out.sends = send_c != 0 || send_d != 0 || send_r != 0;
    out.send_c = send_c, out.send_d = send_d, out.send_r = send_r;
#ifdef TWILL_VITA_NEON
    meter = neon::pan<false>(vl, vr, gl, gr, out.l, out.r, n, peak);
#else
    for (int i = 0; i < n; ++i) {
      const float l = vl[i] * gl, r = vr[i] * gr;
      out.l[i] = l;
      out.r[i] = r;
      peak = std::max(peak, std::max(std::fabs(vl[i]), std::fabs(vr[i])));
      meter = std::max(meter, std::max(std::fabs(l), std::fabs(r)));
    }
#endif
    out.meter = meter;
    if (near_silent(v, peak)) watch_residue(v, out, gl + gr, n, grid_start);

    if (grid_end) {
      finish_grid(v, pc, peak, n, voice_clock);
    } else if (v.gate > 0) {
      v.gate -= n;
      if (v.gate <= 0) release(v, voice_clock);
    }
    if (v.instrument == InstrumentType::Sampler && v.done && grid_end) v.track = -1;
    if (cut_done) v.track = -1;  // faded out after a cut: free
    if (grid_end) {
      v.last_peak = peak;
      peak = 0;
    }
  }
}

void Engine::start_workers(int count, void (*set_priority)(bool), const std::atomic<bool>* follow,
                           bool batch_voices) {
#ifndef __EMSCRIPTEN__
#if !defined(TWILL_PERF_GUEST) && !defined(__vita__)
  if (count > 0 && set_priority) {
    unsigned cpus = std::thread::hardware_concurrency();
#ifdef __linux__
    cpu_set_t mask;
    if (sched_getaffinity(0, sizeof mask, &mask) == 0) cpus = unsigned(CPU_COUNT(&mask));
#endif
    if (cpus > 0) {
      const unsigned limit = cpus > 1 ? cpus - 1 : 0;
      if (unsigned(count) > limit) count = int(limit);
    }
  }
#endif
#ifdef __vita__
  try {
#endif
#if !TWILL_PLUGINS
    if (batch_voices && count >= 0) {
      constexpr int span = 48;
      job_out_.resize(voices_.size() * span);
#ifdef TWILL_VITA_NEON
      parallel_mix_.resize(job_out_.size() * 2 * kSubBlock);
      parallel_mix_peaks_.resize(job_out_.size());
      parallel_tile_peaks_.resize(kMaxMixTiles * kMaxTracks);
      parallel_tile_active_.resize(kMaxMixTiles);
      if (count > 0 && !deferred_effects_) deferred_effects_ = std::make_unique<DeferredEffects>();
      mix_parallel_ok_ = true;
#else
      parallel_mix_.resize(job_out_.size() * 2 * kSubBlock);
      parallel_peaks_.resize(job_out_.size() * kMaxTracks);
      parallel_active_.resize(job_out_.size());
      for (int lane = 0; lane < kMaxPlanLanes; ++lane) {
        plan_voice_lanes_[lane].reserve(voices_.size());
        plan_mix_lanes_[lane].reserve(2 * kMaxPlanLanes);
      }
#endif
      mod_rows_.resize(voices_.size() * kSpanRows * kModulators);
      batch_voices_ = true;
    }
#else
    (void)batch_voices;
#endif
    for (int i = 0; i < count && workers_.size() < kMaxPlanLanes - 1; ++i) {
      const int lane = int(workers_.size()) + 1;
#ifdef __vita__
      if (wake_flag_ < 0) wake_flag_ = sceKernelCreateEventFlag("twill-wake", SCE_EVENT_WAITMULTIPLE, 0, nullptr);
      if (wake_flag_ < 0) break;
#elif defined(__APPLE__)
      wake_signals_[lane] = dispatch_semaphore_create(0);
      if (!wake_signals_[lane]) break;
#endif
      workers_.emplace_back([this, set_priority, follow, lane] { worker_main(set_priority, follow, lane); });
    }
#ifdef __vita__
  } catch (const std::bad_alloc&) {
    if (workers_.empty()) batch_voices_ = false;
  } catch (const std::system_error&) {
    if (workers_.empty()) batch_voices_ = false;
  }
#endif
#else
  (void)count, (void)set_priority, (void)follow, (void)batch_voices;
#endif
}

void Engine::worker_main(void (*set_priority)(bool), const std::atomic<bool>* follow, int lane) {
  perf::AuditRoleScope role_scope(perf::AuditRole::Helper);
  bool real_time = false;
#ifdef TWILL_VITA_NEON
  uint32_t batch_seen = 0;
#else
  uint64_t plan_seen = 0;
#endif
  const uint32_t bit = 1u << lane;
  auto pending = [&] {
    if (!in_callback_.load(std::memory_order_acquire)) return false;
#ifdef TWILL_VITA_NEON
    return batch_unseen(batch_gate_.load(std::memory_order_seq_cst), batch_seen);
#else
    return work_waiting() || plan_lane_generation_[lane].load(std::memory_order_acquire) != plan_seen;
#endif
  };
  while (!quit_workers_.load(std::memory_order_acquire)) {
    const bool want = set_priority && (!follow || follow->load(std::memory_order_relaxed));
    if (want != real_time && set_priority) {
      set_priority(want);
      real_time = want;
    }
    if (!pending()) {
#ifdef TWILL_VITA_NEON
      if (in_callback_.load(std::memory_order_acquire)) {
        wait_for_batch_event();
        continue;
      }
#endif
      const uint32_t seen = wake_epoch_.load(std::memory_order_seq_cst);
      sleepers_.fetch_or(bit, std::memory_order_seq_cst);
      const bool cancel = quit_workers_.load(std::memory_order_acquire) || pending();
      if (cancel && (sleepers_.fetch_and(~bit, std::memory_order_seq_cst) & bit)) continue;
      perf::record(perf::AuditOp::BlockingWait, perf::AuditSite::HelperIdleWait);
#if defined(TWILL_PERF_GUEST)
      (void)seen;
      cpu_relax();
#elif defined(__linux__)
#ifdef TWILL_PERF_COUNTERS
      if (worker_probe_) worker_probe_->park(seen);
      else
#endif
        ::syscall(SYS_futex, reinterpret_cast<const uint32_t*>(&wake_epoch_), FUTEX_WAIT_PRIVATE, seen, nullptr, nullptr, 0);
#elif defined(__vita__)
      (void)seen;
      unsigned int bits = 0;
      sceKernelWaitEventFlag(wake_flag_, bit, SCE_EVENT_WAITOR | SCE_EVENT_WAITCLEAR_PAT, &bits, nullptr);
#elif defined(__APPLE__)
      (void)seen;
      dispatch_semaphore_wait(wake_signals_[lane], DISPATCH_TIME_FOREVER);
#else
      while (wake_epoch_.load(std::memory_order_acquire) == seen)
        std::this_thread::sleep_for(std::chrono::microseconds(50));
#endif
      sleepers_.fetch_and(~bit, std::memory_order_seq_cst);
      continue;
    }
#if TWILL_PLUGINS
    if (plugin_task_state_.load(std::memory_order_acquire) == 1) {
      int posted = 1;
      if (plugin_task_state_.compare_exchange_strong(posted, 2, std::memory_order_acq_rel)) {
        run_plugin_task();
        plugin_task_state_.store(3, std::memory_order_release);
      }
    }
#endif
#ifdef TWILL_VITA_NEON
    if (join_batch(batch_seen)) {
      run_batch_lane();
      batch_gate_.fetch_sub(1, std::memory_order_release);
    }
#else
    const uint64_t lane_generation = plan_lane_generation_[lane].load(std::memory_order_acquire);
    if (lane_generation != plan_seen) {
      plan_seen = lane_generation;
      run_subdivision_helper(lane, lane_generation);
    } else {
      claim_jobs();
    }
#endif
  }
}

// A job of the current grid block not yet taken, or the plugins' block.
bool Engine::work_waiting() const {
  const uint64_t s = job_state_.load(std::memory_order_seq_cst);
  if ((uint32_t(s >> 16) & 0xffff) > (uint32_t(s) & 0xffff)) return true;
#if TWILL_PLUGINS
  if (plugin_task_state_.load(std::memory_order_seq_cst) == 1) return true;
#endif
#ifdef TWILL_PERF_COUNTERS
  if (worker_probe_) worker_probe_->empty_queue();
#endif
  return false;
}

void Engine::wake_sleepers() {
#ifdef TWILL_VITA_NEON
  signal_batch_event();
#endif
  const uint32_t waiting = sleepers_.exchange(0, std::memory_order_seq_cst);
  if (!waiting) return;
  wake_epoch_.fetch_add(1, std::memory_order_seq_cst);
#if defined(TWILL_PERF_GUEST)
  (void)0;
#elif defined(__linux__)
#ifdef TWILL_PERF_COUNTERS
  if (worker_probe_) return worker_probe_->notify();
#endif
  ::syscall(SYS_futex, reinterpret_cast<uint32_t*>(&wake_epoch_), FUTEX_WAKE_PRIVATE, INT_MAX, nullptr, nullptr, 0);
#elif defined(__vita__)
  sceKernelSetEventFlag(wake_flag_, waiting);
#elif defined(__APPLE__)
  for (int lane = 1; lane <= int(workers_.size()); ++lane)
    if (waiting & (1u << lane)) dispatch_semaphore_signal(wake_signals_[lane]);
#else
  (void)0;
#endif
}

// Takes the current grid block's voices until none are left, rendering each.
void Engine::claim_jobs() {
  for (;;) {
    uint64_t s = job_state_.load(std::memory_order_acquire);
    const uint32_t count = uint32_t(s >> 16) & 0xffff, next = uint32_t(s) & 0xffff;
    if (next >= count) {
#ifdef TWILL_PERF_COUNTERS
      if (worker_probe_) worker_probe_->claim(next, 0);
#endif
      return;
    }
    // The block's details, read before taking the jobs: valid if the take succeeds, since nothing
    // changes them while a job of the block is still to be taken.
    const int n = job_n_.load(std::memory_order_relaxed);
    const bool gs = job_grid_start_.load(std::memory_order_relaxed), ge = job_grid_end_.load(std::memory_order_relaxed);
    const float glide = job_glide_.load(std::memory_order_relaxed);
    const int lanes = 1 + int(workers_.size());
    const int group = dispatch::claim_group_size(ordered_costs_.data(), int(count), int(next), lanes,
                                                 dispatch::kProductionPolicy.grouping);
    const uint32_t take = uint32_t(std::min<int>(group, int(count - next)));
    if (!job_state_.compare_exchange_weak(s, s + take, std::memory_order_acq_rel, std::memory_order_acquire)) {
#ifdef TWILL_PERF_COUNTERS
      if (worker_probe_) worker_probe_->claim(next, 0);
#endif
      continue;
    }
#ifdef TWILL_PERF_COUNTERS
    if (worker_probe_) worker_probe_->claim(next, take);
#endif
    for (uint32_t k = 0; k < take; ++k) render_task(task_order_[next + k], n, gs, ge, glide);
    job_done_.fetch_add(int(take), std::memory_order_release);
  }
}

#ifndef TWILL_VITA_NEON
bool Engine::subdivision_eligible() const {
#ifndef TWILL_VITA_NEON
  const int lanes = 1 + int(workers_.size());
  if (lanes < 2 || lanes > kMaxPlanLanes || batch_size_ <= 1) return false;
  if (parallel_mix_.size() < size_t(batch_size_) * 2 * kSubBlock) return false;
  if (parallel_peaks_.size() < size_t(batch_size_) * kMaxTracks) return false;
  if (parallel_active_.size() < size_t(batch_size_)) return false;
  if (!snap_) return false;
  for (const SnapTrack& track : snap_->tracks) {
    if (track.send_chorus != 0 || track.send_delay != 0 || track.send_reverb != 0) return false;
#if TWILL_PLUGINS
    if (track.instrument == InstrumentType::Plugin) return false;
#endif
  }
  for (int k = 0; k < n_jobs_; ++k) {
    const Voice& v = *voices_[size_t(jobs_[k])];
    if (v.send_add[0] != 0 || v.send_add[1] != 0 || v.send_add[2] != 0) return false;
  }
#if TWILL_PLUGINS
  if (plugin_task_state_.load(std::memory_order_relaxed) != 0) return false;
#endif
  return true;
#else
  return false;
#endif
}

void Engine::render_subdivision_jobs(int n, bool grid_start, bool grid_end, float glide_step) {
  const int lanes = 1 + int(workers_.size());
  const int tasks = task_count();
  for (int lane = 0; lane < lanes; ++lane) {
    plan_voice_lanes_[lane].clear();
    plan_mix_lanes_[lane].clear();
  }
  int64_t loads[kMaxPlanLanes] = {};
  for (int slot = 0; slot < tasks; ++slot) {
    const int task = task_order_[slot];
    const int cost = task_costs_[task];
    const int lane = dispatch::pick_lpt_lane(loads, lanes);
    loads[lane] += cost;
    plan_voice_lanes_[lane].push_back(SubdivisionTask{task, 0, batch_size_});
  }
  const int mix_tiles = dispatch::mix_tile_count(batch_size_, lanes);
  if (mix_tiles > 0) {
    int tile_blocks[kMaxPlanLanes * 2];
    int tile_cost[kMaxPlanLanes * 2];
    int tile_order[kMaxPlanLanes * 2];
    int block = 0;
    for (int tile = 0; tile < mix_tiles; ++tile) {
      tile_blocks[tile] = dispatch::mix_tile_blocks(batch_size_, lanes, tile);
      tile_cost[tile] = tile_blocks[tile] * n_jobs_ * dispatch::kMixVoiceBlockTickCost;
      tile_order[tile] = tile;
      block += tile_blocks[tile];
      if (block > batch_size_) break;
    }
    dispatch::order_tasks(tile_cost, mix_tiles, tile_order);
    for (int lane = 0; lane < lanes; ++lane) loads[lane] = 0;
    int start[kMaxPlanLanes * 2];
    int at = 0;
    for (int tile = 0; tile < mix_tiles; ++tile) {
      start[tile] = at;
      at += tile_blocks[tile];
    }
    for (int slot = 0; slot < mix_tiles; ++slot) {
      const int tile = tile_order[slot];
      const int lane = dispatch::pick_lpt_lane(loads, lanes);
      loads[lane] += tile_cost[tile];
      plan_mix_lanes_[lane].push_back(SubdivisionTask{tile, start[tile], tile_blocks[tile]});
    }
  }
  const uint64_t generation = ++plan_generation_;
  plan_phase0_done_.store(0, std::memory_order_relaxed);
  plan_phase1_done_.store(0, std::memory_order_relaxed);
  plan_phase1_ready_.store(0, std::memory_order_relaxed);
  parallel_mix_ready_ = mix_tiles > 0;
  for (int lane = 1; lane < lanes; ++lane)
    plan_lane_generation_[lane].store(generation, std::memory_order_release);
  wake_sleepers();
  for (const SubdivisionTask& task : plan_voice_lanes_[0])
    render_task(task.task, n, grid_start, grid_end, glide_step);
  plan_phase0_done_.fetch_add(1, std::memory_order_acq_rel);
  int spins = 0;
  while (plan_phase0_done_.load(std::memory_order_acquire) < lanes) {
    if (quit_workers_.load(std::memory_order_relaxed)) break;
    wait_for_workers(spins);
  }
  plan_phase1_ready_.store(generation, std::memory_order_release);
  for (const SubdivisionTask& task : plan_mix_lanes_[0])
    render_parallel_mix_tile(task.block_start, task.block_count);
  plan_phase1_done_.fetch_add(1, std::memory_order_acq_rel);
  spins = 0;
  while (plan_phase1_done_.load(std::memory_order_acquire) < lanes) {
    if (quit_workers_.load(std::memory_order_relaxed)) break;
    wait_for_workers(spins);
  }
}

void Engine::run_subdivision_helper(int lane, uint64_t generation) {
  const int n = job_n_.load(std::memory_order_relaxed);
  const bool gs = job_grid_start_.load(std::memory_order_relaxed);
  const bool ge = job_grid_end_.load(std::memory_order_relaxed);
  const float glide = job_glide_.load(std::memory_order_relaxed);
  for (const SubdivisionTask& task : plan_voice_lanes_[lane]) {
    if (quit_workers_.load(std::memory_order_relaxed)) return;
    render_task(task.task, n, gs, ge, glide);
  }
  plan_phase0_done_.fetch_add(1, std::memory_order_acq_rel);
  int spins = 0;
  while (plan_phase1_ready_.load(std::memory_order_acquire) != generation) {
    if (quit_workers_.load(std::memory_order_relaxed)) return;
    wait_for_workers(spins);
  }
  for (const SubdivisionTask& task : plan_mix_lanes_[lane])
    render_parallel_mix_tile(task.block_start, task.block_count);
  plan_phase1_done_.fetch_add(1, std::memory_order_acq_rel);
}

void Engine::render_parallel_mix_tile(int block_start, int block_count) {
  for (int b = block_start; b < block_start + block_count; ++b) {
    float* dst = parallel_mix_.data() + size_t(b) * 2 * kSubBlock;
    std::fill(dst, dst + 2 * kSubBlock, 0.0f);
    float local_peaks[kMaxTracks] = {};
    int count = 0;
    for (int k = 0; k < n_jobs_; ++k) {
      const VoiceOut& vo = job_out_[size_t(k) * batch_size_ + b];
      if (vo.tl < 0) continue;
      for (int i = 0; i < kSubBlock; ++i) {
        dst[2 * i] += vo.l[i];
        dst[2 * i + 1] += vo.r[i];
      }
      local_peaks[vo.tl] = std::max(local_peaks[vo.tl], vo.meter);
      ++count;
    }
    for (int t = 0; t < kMaxTracks; ++t) parallel_peaks_[size_t(b) * kMaxTracks + t] = local_peaks[t];
    parallel_active_[size_t(b)] = count;
  }
}
#endif

// This grid block's voices (jobs_), shared out between the audio thread and the helpers.
void Engine::render_jobs() {
#ifdef TWILL_VITA_NEON
  dispatch_batch(BatchPhase::Voices);
#else
  job_done_.store(0, std::memory_order_relaxed);
  const uint64_t block = (job_state_.load(std::memory_order_relaxed) >> 32) + 1;
  const int tasks = task_count();
  job_state_.store(block << 32 | uint64_t(tasks) << 16, std::memory_order_release);
  wake_sleepers();
#ifdef TWILL_PERF_COUNTERS
  if (worker_probe_) worker_probe_->published();
#endif
  claim_jobs();
  int spins = 0;
  while (job_done_.load(std::memory_order_acquire) < tasks) {
    if (quit_workers_.load(std::memory_order_relaxed)) break;
    wait_for_workers(spins);
  }
#endif
}

#ifdef TWILL_VITA_NEON
void Engine::dispatch_batch(BatchPhase phase) {
  batch_phase_ = phase;
  next_batch_task_.store(0, std::memory_order_relaxed);
  batch_gate_.fetch_add(kBatchStep | kBatchOpen, std::memory_order_seq_cst);
  wake_sleepers();
  run_batch_lane();
  batch_gate_.fetch_and(~kBatchOpen, std::memory_order_acq_rel);
  int spins = 0;
  while ((batch_gate_.load(std::memory_order_acquire) & kBatchHelpers) && !quit_workers_.load(std::memory_order_acquire))
    wait_for_workers(spins);
}

bool Engine::join_batch(uint32_t& seen) {
  uint32_t gate = batch_gate_.load(std::memory_order_acquire);
  while (batch_unseen(gate, seen))
    if (batch_gate_.compare_exchange_weak(gate, gate + 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
      seen = gate / kBatchStep;
      return true;
    }
  return false;
}

void Engine::run_batch_lane() {
  if (batch_phase_ == BatchPhase::Mix) {
    const int tiles = mix_tiles();
    for (;;) {
      const int tile = next_batch_task_.fetch_add(1, std::memory_order_relaxed);
      if (tile >= tiles) return;
      render_mix_tile(tile, tile * batch_size_ / tiles, (tile + 1) * batch_size_ / tiles);
    }
  }
  if (batch_phase_ == BatchPhase::Effects) return run_effects();
  const int n = job_n_.load(std::memory_order_relaxed);
  const bool gs = job_grid_start_.load(std::memory_order_relaxed);
  const bool ge = job_grid_end_.load(std::memory_order_relaxed);
  const float glide = job_glide_.load(std::memory_order_relaxed);
  const int tasks = task_count();
  for (;;) {
    const int slot = next_batch_task_.fetch_add(1, std::memory_order_relaxed);
    if (slot >= tasks) return;
    render_task(task_order_[slot], n, gs, ge, glide);
  }
}
#endif

void Engine::render(float* out, int frames, bool allow_workers) {
  // Timed as a whole, so the load counts everything the callback does.
  const int64_t start_us = engine_time_us();
#if TWILL_PLUGINS
  allow_workers = true;
#endif
  const bool parallel = !workers_.empty() && allow_workers;
  if (parallel) in_callback_.store(true, std::memory_order_release);
  render_block(out, frames, start_us);
  if (parallel) {
    in_callback_.store(false, std::memory_order_release);
#ifdef TWILL_VITA_NEON
    signal_batch_event();
#endif
  }
  if (frames <= 0) return;
  const int64_t elapsed_us = std::max<int64_t>(engine_time_us() - start_us, 0);
  last_block_us_.store(uint32_t(std::min<int64_t>(elapsed_us, 0xffffffffll)), std::memory_order_relaxed);
  const double took = double(elapsed_us) * 1e-6;
  const float load = float(took * sample_rate_ / frames);
  const float a = 1.0f - std::exp(-float(frames) / sample_rate_);  // about a second
  load_avg_.store(load_avg_.load(std::memory_order_relaxed) + (load - load_avg_.load(std::memory_order_relaxed)) * a,
                  std::memory_order_relaxed);
  if (load > load_peak_.load(std::memory_order_relaxed)) load_peak_.store(load, std::memory_order_relaxed);
  if (load > load_max_.load(std::memory_order_relaxed)) load_max_.store(load, std::memory_order_relaxed);
  if (load > 1) late_.fetch_add(1, std::memory_order_relaxed);
}

int Engine::span_length(int frames, bool playing, double tps) {
  const int capacity = int(job_out_.size() / size_t(std::max(1, n_jobs_)));
  const int cap = std::min(capacity, frames / kSubBlock);
  if (!playing) return cap;
  double from = tick_;
  bool note = false;
  note_probe_ = &note;
  if (cap >= 8) {
    const double until = anchor_tick_ + double(clock_ + cap * kSubBlock - anchor_clock_) * tps;
    if ((!snap_->loop || until < snap_->loop_end) &&
        std::all_of(snap_->tracks.begin(), snap_->tracks.end(), [](const SnapTrack& t) {
          return !t.audible || (t.swing <= kSwingStraight && t.timing_ms == 0);
        })) {
      schedule(from - 1.0, until + 1.0);
      if (!note) {
        note_probe_ = nullptr;
        return cap;
      }
      auto has_note = [&](int grids) {
        const double to = anchor_tick_ + double(clock_ + uint64_t(grids) * kSubBlock - anchor_clock_) * tps;
        note = false;
        schedule(from, to);
        return note;
      };
      int lo = 2, hi = cap;
      if (!has_note(hi)) {
        note_probe_ = nullptr;
        return cap;
      }
      while (lo < hi) {
        const int mid = (lo + hi) / 2;
        if (has_note(mid)) hi = mid;
        else lo = mid + 1;
      }
      note_probe_ = nullptr;
      return lo - 1;
    }
  }
  int grids = 1;
  for (; grids < cap; ++grids) {
    const uint64_t end = clock_ + (grids + 1) * kSubBlock;
    const double to = anchor_tick_ + double(end - anchor_clock_) * tps;
    if (snap_->loop && from < snap_->loop_end && to >= snap_->loop_end) break;
    schedule(from, to);
    if (note) break;
    from = to;
  }
  note_probe_ = nullptr;
  return grids;
}

void Engine::prepare_voices(bool grid_start, float glide_step) {
  // The voices that sound in this grid block, in order. Their modulators are updated here, one
  // after another: the random LFOs share one generator.
  n_jobs_ = 0;
  for (size_t vi = 0; vi < voices_.size(); ++vi) {
    Voice& v = *voices_[vi];
    if (v.track < 0) continue;
    if (v.track >= int(snap_->tracks.size())) {  // its track went away
      v.track = -1;
      continue;
    }
    const SnapTrack& t = snap_->tracks[size_t(v.track)];
    // The track changed instrument under this voice, or the voice was never one that sounds
    // here (MIDI Out tracks play on the MIDI device, not on voices).
    if (t.instrument != v.instrument || v.instrument == InstrumentType::MidiOut) {
      v.track = -1;
      continue;
    }
    // Track settings can change while a note sounds; the note keeps its pitch and locks.
    // Modulators go on top.
    if (grid_start && v.asleep && v.gate <= 0) v.asleep = false;
    if (grid_start) update_modulators(v, t, clock_);
    prepare_controls(int(vi), v, t, grid_start, glide_step, 0);
    jobs_[n_jobs_++] = int(vi);
  }
}

void Engine::prepare_controls(int vi, const Voice& v, const SnapTrack& t, bool grid_start, float glide_step,
                              int row) {
  const int tl = v.track < kMaxTracks ? v.track : 0;
  int lane_count = 0;
  LaneValue lanes[kMaxLanesPerClip];
  for (int i = 0; v.track < kMaxTracks && i < lane_counts_[tl]; ++i)
    if (shapes_voice(lane_ids_[tl][i])) lanes[lane_count++] = LaneValue{lane_ids_[tl][i], lane_values_[tl][i][row]};
  const float* mod_out = row ? mod_rows_.data() + (size_t(vi) * kSpanRows + size_t(row)) * kModulators : v.mod_out;
  const bool shared = row == 0;
  auto same_control = [&](const ControlCacheEntry& e) {
    if (!e.valid || e.lane_count != lane_count || e.lock_count != v.note.num_locks) return false;
    if (!(e.base_macro == t.macro) || !(e.base_tone == t.tone)) return false;
    for (int i = 0; i < lane_count; ++i)
      if (e.lanes[i].id != lanes[i].id || e.lanes[i].value != lanes[i].value) return false;
    for (int i = 0; i < v.note.num_locks; ++i)
      if (e.locks[i].id != v.note.locks[i].id || e.locks[i].value != v.note.locks[i].value) return false;
    return true;
  };
  ControlCacheEntry& control = control_cache_[size_t(vi)];
  if (!same_control(control)) {
    uint32_t h = 2166136261u;
    h = hash_macro(h, t.macro);
    h = hash_tone(h, t.tone);
    h = hash_u32(h, uint32_t(lane_count));
    for (int i = 0; i < lane_count; ++i) {
      h = hash_u32(h, uint32_t(lanes[i].id));
      h = hash_f32(h, lanes[i].value);
    }
    h = hash_u32(h, uint32_t(v.note.num_locks));
    for (int i = 0; i < v.note.num_locks; ++i) {
      h = hash_u32(h, uint32_t(v.note.locks[i].id));
      h = hash_f32(h, v.note.locks[i].value);
    }
    bool found = false;
    for (size_t j = 0; shared && j < control_cache_.size(); ++j) {
      if (int(j) == vi) continue;
      const ControlCacheEntry& other = control_cache_[j];
      if (!other.valid || other.hash != h || !same_control(other)) continue;
      control = other;
      found = true;
      break;
    }
    if (!found) {
      perf::add(perf::kParameterSetupEvaluations);
      control.valid = true;
      control.hash = h;
      control.base_macro = t.macro;
      control.base_tone = t.tone;
      control.lane_count = lane_count;
      for (int i = 0; i < lane_count; ++i) control.lanes[i] = lanes[i];
      control.lock_count = v.note.num_locks;
      for (int i = 0; i < v.note.num_locks; ++i) control.locks[i] = v.note.locks[i];
      MacroSettings m = t.macro;
      ToneSettings tn = t.tone;
      for (int i = 0; i < lane_count; ++i) {
        const ParamId id = lanes[i].id;
        if (id < 20) m.set(id, lanes[i].value);
        else if (id >= 40 && id < 60) tn.set(id, lanes[i].value);
      }
      for (int i = 0; i < v.note.num_locks; ++i) {
        const ParamId id = v.note.locks[i].id;
        if (id < 20) m.set(id, v.note.locks[i].value);
        else if (id >= 40 && id < 60) tn.set(id, v.note.locks[i].value);
      }
      control.macro = m;
      control.tone = tn;
    }
  }
  PreparedVoice& p = prepared_[size_t(vi)];
  p.macro = control.macro;
  p.tone = control.tone;
  p.pitch_offset = 0;
  for (int m = 0; m < kModulators; ++m) {
    const Modulator& mod = t.mods[m];
    if (mod.type == ModType::Off || mod.dest == kParamNone) continue;
    const float amount = mod.depth * mod_out[m];
    if (mod.dest == kParamPitch) {
      p.pitch_offset += amount * 24;
    } else if (const ParamInfo* info = param_info(mod.dest)) {
      if (mod.dest < 20)
        p.macro.set(mod.dest, p.macro.get(mod.dest) + amount * (info->max - info->min));
      else if (mod.dest >= 40 && mod.dest < 60)
        p.tone.set(mod.dest, p.tone.get(mod.dest) + amount * (info->max - info->min));
    }
  }
  p.filter_valid = false;
  if (grid_start) {
    const float sr = float(sample_rate_);
    auto same_filter = [&](const FilterCacheEntry& e) { return e.valid && e.coeff.matches(p.tone, sr); };
    FilterCacheEntry& filter = filter_cache_[size_t(vi)];
    if (!same_filter(filter)) {
      uint32_t h = 2166136261u;
      h = hash_u32(h, uint32_t(p.tone.filter));
      h = hash_f32(h, p.tone.cutoff);
      h = hash_f32(h, p.tone.resonance);
      h = hash_f32(h, p.tone.hp_cutoff);
      h = hash_f32(h, sr);
      bool found = false;
      for (size_t j = 0; shared && j < filter_cache_.size(); ++j) {
        if (int(j) == vi) continue;
        const FilterCacheEntry& other = filter_cache_[j];
        if (!other.valid || other.hash != h || !same_filter(other)) continue;
        filter = other;
        found = true;
        break;
      }
      if (!found) {
        filter.valid = true;
        filter.hash = h;
        filter.coeff = compute_tone_filter(p.tone, sr);
      }
    }
    p.filter = filter.coeff;
    p.filter_valid = true;
  }
  if (t.instrument == InstrumentType::Wave) return;
  float note = v.glide_note;
  if (grid_start) note += (v.pitch_target - note) * glide_step;
  note += p.pitch_offset;
  auto same_macro = [&](const MacroCacheEntry& e) {
    return e.valid && e.amp_mode == p.tone.amp_mode && e.note == note && e.macro == p.macro;
  };
  MacroCacheEntry& macro = macro_cache_[size_t(vi)];
  if (!same_macro(macro)) {
    uint32_t h = 2166136261u;
    h = hash_macro(h, p.macro);
    h = hash_u32(h, uint32_t(p.tone.amp_mode));
    h = hash_f32(h, note);
    bool found = false;
    for (size_t j = 0; shared && j < macro_cache_.size(); ++j) {
      if (int(j) == vi) continue;
      const MacroCacheEntry& other = macro_cache_[j];
      if (!other.valid || other.hash != h || !same_macro(other)) continue;
      macro = other;
      found = true;
      break;
    }
    if (!found) {
      perf::add(perf::kMacroParamEvaluations);
      macro.valid = true;
      macro.hash = h;
      macro.macro = p.macro;
      macro.amp_mode = p.tone.amp_mode;
      macro.note = note;
      macro.params = macro_params_for(p.macro, p.tone, note);
    }
  }
  p.macro_params = macro.params;
  p.macro_note = note;
  p.macro_valid = true;
}

MacroParams Engine::prepared_macro_params(int vi, float note) {
  const PreparedVoice& p = prepared_[size_t(vi)];
  if (p.macro_valid && p.macro_note == note) return p.macro_params;
  perf::add(perf::kMacroParamEvaluations);
  return macro_params_for(p.macro, p.tone, note);
}

int Engine::voice_cost(int job) const {
  const Voice& v = *voices_[size_t(jobs_[job])];
  if (v.asleep) return 1;
  const SnapTrack* track = v.track >= 0 && v.track < int(snap_->tracks.size()) ? &snap_->tracks[size_t(v.track)] : nullptr;
  return dispatch::estimated_voice_cost(v.instrument != InstrumentType::Macro,
                                       track ? track->macro.engine : 8, batch_size_);
}

void Engine::estimate_task_costs(int tasks) {
#ifdef TWILL_VITA_NEON
  if (grouped_) {
    for (int k = 0; k < tasks; ++k) {
      int sum = 0;
      for (int i = 0; i < groups_[k].count; ++i) sum += voice_cost(groups_[k].first[i]);
      task_costs_[k] = sum;
    }
    return;
  }
#endif
  for (int k = 0; k < tasks; ++k) task_costs_[k] = voice_cost(k);
}

#ifdef TWILL_PERF_COUNTERS
void Engine::record_dispatch(int tasks) {
  if (dispatch_recorder_)
    dispatch_recorder_->record(task_costs_.data(), tasks, task_order_.data(), jobs_.data(), n_jobs_, batch_size_);
}
#endif

void Engine::render_voices(int n, bool grid_start, bool grid_end, float glide_step) {
#ifdef TWILL_VITA_NEON
  grouped_ = 0;
  if (batch_voices_ && grid_start && grid_end && n_jobs_ <= kGroupSlots && batch_size_ >= 4) pack_groups();
#endif
  const int tasks = task_count();
  estimate_task_costs(tasks);
  dispatch::order_tasks(task_costs_.data(), tasks, task_order_.data());
  for (int k = 0; k < tasks; ++k) ordered_costs_[k] = task_costs_[task_order_[k]];
#ifdef TWILL_PERF_COUNTERS
  record_dispatch(tasks);
#endif
  const int lanes = 1 + int(workers_.size());
  const int64_t work = dispatch::total_cost(ordered_costs_.data(), tasks);
#ifdef TWILL_VITA_NEON
  const bool threaded = in_callback_.load(std::memory_order_relaxed) && !workers_.empty() &&
                        !dispatch::use_serial_path(tasks, work, lanes, dispatch::kProductionPolicy);
#else
  const bool threaded = in_callback_.load(std::memory_order_relaxed) && !workers_.empty() &&
                        (!batch_voices_ || batch_size_ >= 4) &&
                        !dispatch::use_serial_path(tasks, work, lanes, dispatch::kProductionPolicy);
#endif
  if (threaded) {
    job_n_.store(n, std::memory_order_relaxed);
    job_grid_start_.store(grid_start, std::memory_order_relaxed);
    job_grid_end_.store(grid_end, std::memory_order_relaxed);
    job_glide_.store(glide_step, std::memory_order_relaxed);
#ifdef TWILL_VITA_NEON
    render_jobs();
#else
    if (subdivision_eligible()) {
      render_subdivision_jobs(n, grid_start, grid_end, glide_step);
    } else {
      parallel_mix_ready_ = false;
      render_jobs();
    }
#endif
  } else {
#ifndef TWILL_VITA_NEON
    parallel_mix_ready_ = false;
#endif
    for (int k = 0; k < tasks; ++k) render_task(task_order_[k], n, grid_start, grid_end, glide_step);
  }
}

void Engine::finish_master(float* block, int n, float& master_peak) {
  // The sample browser's preview, straight to the output.
  if (preview_ && sample_rate_ != kSampleRate) {
    const SampleData& s = *preview_;
    const auto at = [&](int frame, int ch) { return s.at(std::max(0, std::min(s.frames - 1, frame)), ch); };
    for (int i = 0; i < n && preview_; ++i) {
      const int k = int(preview_at_);
      const float t = float(preview_at_ - k);
      for (int ch = 0; ch < 2; ++ch) {
        const int from = s.channels == 1 ? 0 : ch;
        block[2 * i + ch] += 0.8f * hermite4(at(k - 1, from), at(k, from), at(k + 1, from), at(k + 2, from), t);
      }
      preview_at_ += sample_step_;
      if (preview_at_ >= s.frames) preview_ = nullptr;
    }
  } else if (preview_) {
    for (int i = 0; i < n && preview_; ++i) {
      block[2 * i] += 0.8f * preview_->left(preview_pos_);
      block[2 * i + 1] += 0.8f * preview_->right(preview_pos_);
      if (++preview_pos_ >= preview_->frames) preview_ = nullptr;
    }
  }
  // Master, a grid block at a time so automation lands the same at any callback size: EQ
  // (bypassed when flat), compressor, then level and the limiter.
  if (!master_bypass_) {
    effects_->master_eq(mix_, block, n);
    effects_->master_compressor(mix_, block, n);
    effects_->master_out(mix_, block, n, output_boost_.load(std::memory_order_relaxed));
  }
  int meter_at = 0;
#ifdef TWILL_VITA_NEON
  auto peak = vdupq_n_f32(master_peak);
  for (; meter_at + 4 <= 2 * n; meter_at += 4) peak = vmaxq_f32(peak, vabsq_f32(vld1q_f32(block + meter_at)));
  master_peak = neon::maximum(peak);
#endif
  for (; meter_at < 2 * n; ++meter_at) master_peak = std::max(master_peak, std::fabs(block[meter_at]));
}

void Engine::render_block(float* out, int frames, int64_t wall_us) {
  perf::add(perf::kEngineBlocks);
#ifdef TWILL_PERF_COUNTERS
  const uint64_t trace_begin = clock_;
  auto record_trace = [this, trace_begin] {
    if (trace_)
      trace_->record(perf::TraceEvent{perf::TraceKind::Block, perf::TraceStage::Setup, uint64_t(trace_->size()), 0,
                                      trace_begin, clock_});
  };
#endif
  Command cmd;
  for (;;) {
    if (snap_ && !outgoing_.has_space()) {
      perf::record(perf::AuditOp::PollFail, perf::AuditSite::SnapshotOutgoingPoll);
      break;
    }
    Snapshot* s = incoming_.exchange(nullptr, std::memory_order_acq_rel);
    if (!s) {
      perf::record(perf::AuditOp::PollFail, perf::AuditSite::SnapshotIncomingPoll);
      break;
    }
    const bool reanchor = !snap_ || (tempo_override_ <= 0 && snap_->tempo != s->tempo);
    if (snap_) (void)outgoing_.push(snap_);
    if (reanchor) {
      anchor_tick_ = tick_;
      anchor_clock_ = clock_;
    }
    snap_ = s;
    moving_ = std::any_of(s->clips.begin(), s->clips.end(), [](const SnapClip& clip) { return !clip.lanes.empty(); }) ||
              std::any_of(s->tracks.begin(), s->tracks.end(), [](const SnapTrack& track) {
                return std::any_of(std::begin(track.mods), std::end(track.mods),
                                   [](const Modulator& mod) { return mod.type != ModType::Off; });
              });
    if (moving_) refresh_lfo_steps();
    for (auto& v : voices_) {
      if (v->track < 0 || v->instrument != InstrumentType::Sampler || !v->sample) continue;
      bool used = false;
      if (v->track < int(snap_->tracks.size())) {
        const SnapTrack& t = snap_->tracks[size_t(v->track)];
        used = t.sample == v->sample;
        for (const SampleData* k : t.kit) used = used || k == v->sample;
        for (const SnapZone& z : t.zones) used = used || z.sample == v->sample;
      }
      if (!used) v->track = -1;
    }
#if TWILL_PLUGINS
    sync_plugins();
#endif
    revision_.store(snap_->revision);
  }
  for (;;) {
    if (!commands_.pop(cmd)) {
      perf::record(perf::AuditOp::PollFail, perf::AuditSite::CommandPoll);
      break;
    }
    apply_command(cmd);
  }
  callbacks_.fetch_add(1);

  std::fill(out, out + 2 * frames, 0.0f);
  if (!midi_out_.push(MidiEvent{MidiEvent::Anchor, clock_, wall_us, MidiMessage{}}))
    perf::record(perf::AuditOp::PollFail, perf::AuditSite::MidiOutPoll);
  if (!snap_) {
#ifdef TWILL_PERF_COUNTERS
    record_trace();
#endif
    return;
  }

  post_gain_ = std::max(1.0f, snap_->loudest_master_gain * output_boost_.load(std::memory_order_relaxed));
  excess_gain_ = std::max(1.0f, post_gain_ / kPostGainRoom);
  effects_->set_excess_gain(excess_gain_);
  envelope_floor_ = std::min(Adsr::kSilence, kFaintestCut / post_gain_);
  const bool playing = playing_.load();
  const double tps = tempo() * kTicksPerQuarter / (60.0 * sample_rate_);
  const float glide_step = glide_step_;
  float grid_buses[3][2 * kSubBlock];
  float *bus_chorus = grid_buses[0], *bus_delay = grid_buses[1], *bus_reverb = grid_buses[2];
  float peaks[kMaxTracks] = {};
  float master_peak = 0;
  int active = 0;
#ifdef TWILL_VITA_NEON
  const bool can_defer = deferred_effects_ && !workers_.empty() && in_callback_.load(std::memory_order_relaxed) &&
                         frames >= 8 * kSubBlock && frames <= kDeferredFrames;
  bool batch_mixed = false;
#endif

  int batch_at = 0;
  for (int pos = 0; pos < frames;) {
    // A callback can end partway through a grid block; the rest of it comes next callback. Work
    // that happens once per block runs at its start (grid_start) or end (grid_end) only, so a
    // split block behaves exactly like a whole one.
    const uint64_t grid_clock = this->grid_clock();
    const int n = std::min(int(kSubBlock - grid_clock % kSubBlock), frames - pos);
    const bool grid_start = grid_clock % kSubBlock == 0;
    const bool grid_end = (grid_clock + uint64_t(n)) % kSubBlock == 0;
#if TWILL_PLUGINS
    // A plugin block ends here: each plugin plays it, and it sounds over the one starting.
    if (clock_ % kPluginBlock == 0) run_plugins();
#endif
    if (playing && grid_start) {
      // Notes for the whole grid block start at its first sample. Ticks come from the anchor
      // rather than being summed per block, so long playback doesn't drift.
      const uint64_t block_end = clock_ + kSubBlock;
      double t0 = tick_, t1 = anchor_tick_ + double(block_end - anchor_clock_) * tps;
      if (snap_->loop && t0 < snap_->loop_end && t1 >= snap_->loop_end) {
        schedule(t0, snap_->loop_end);
        first_block_ = false;
        looped_ = true;
        t1 = snap_->loop_start + (t1 - snap_->loop_end);
        anchor_tick_ = t1;
        anchor_clock_ = block_end;
        schedule(snap_->loop_start, t1);
      } else {
        if (!batch_at) schedule(t0, t1);
      }
      first_block_ = false;
      tick_ = t1;
      elapsed_ += kSubBlock * tps;
    }
    // MIDI Out notes due to end.
    if (pending_count_) {
      for (PendingOff& p : pending_offs_) {
        if (p.samples <= 0) continue;
        if (p.samples <= n) {
          midi_out(MidiMessage{p.status, p.pitch, 0}, clock_ + uint64_t(p.samples));
          p.samples = 0;
          if (!--pending_count_) break;
        } else {
          p.samples -= n;
        }
      }
    }
#if TWILL_PLUGINS
    // Plugin notes due to end.
    for (PluginOff& p : plugin_offs_)
      if (p.samples > 0 && p.samples <= n) {
        plugin_event(p.track, p.pitch, 0, clock_ + uint64_t(p.samples));
        p.samples = 0;
      } else if (p.samples > 0) {
        p.samples -= n;
      }
#endif
    // MIDI clock: 24 a beat, on its own steady grid (not the song position, which jumps at loops).
    if (playing && snap_->midi_clock_out) {
      const double every = 60.0 * sample_rate_ / (tempo() * 24);
      if (next_midi_clock_ < double(clock_)) next_midi_clock_ = double(clock_);  // just switched on
      while (next_midi_clock_ < double(clock_ + uint64_t(n))) {
        midi_out(MidiMessage{0xF8, 0, 0}, uint64_t(next_midi_clock_ + 0.5));
        next_midi_clock_ += every;
      }
    }
    if (grid_start) {
      if (!batch_at) {
        if (!playing || !moving_) std::fill(std::begin(lane_counts_), std::end(lane_counts_), 0);
        else update_lanes(tick_, 0);
        if (moving_) update_track_lfos(playing, tick_);
      }
      if (playing && moving_) update_midi_cc(batch_at);
      if (!batch_at || mix_moves_) set_mix(batch_at);
    }

    bool cleared = false;
#ifdef TWILL_VITA_NEON
    if (can_defer) {
      bus_chorus = deferred_effects_->lanes[kChorusLane].send + 2 * pos;
      bus_delay = deferred_effects_->lanes[kDelayLane].send + 2 * pos;
      bus_reverb = deferred_effects_->lanes[kReverbLane].send + 2 * pos;
    }
#endif
    auto clear_buses = [&] {
      std::fill_n(bus_chorus, 2 * kSubBlock, 0.0f);
      std::fill_n(bus_delay, 2 * kSubBlock, 0.0f);
      std::fill_n(bus_reverb, 2 * kSubBlock, 0.0f);
      cleared = true;
    };
#if TWILL_PLUGINS
    clear_buses();
#endif
    if (!batch_at) {
      prepare_voices(grid_start, glide_step);
      batch_size_ = batch_voices_ && grid_start && grid_end
                        ? prepare_rows(span_length(frames - pos, playing, tps), playing, tps)
                        : 1;
      render_voices(n, grid_start, grid_end, glide_step);
#ifdef TWILL_VITA_NEON
      const bool mixed = batch_size_ > 1 && !deferred_grids_ && mix_dry_span(out + 2 * pos, peaks, master_peak, active);
      if (mixed) {
        const int length = batch_size_ * kSubBlock;
        pos += length;
        clock_ += uint64_t(length);
        if (playing) {
          tick_ = anchor_tick_ + double(clock_ - anchor_clock_) * tps;
          for (int j = 1; j < batch_size_; ++j) elapsed_ += kSubBlock * tps;
        }
        continue;
      }
      batch_mixed = can_defer && mix_wet_span(out, pos, peaks, active);
#endif
    }
#ifdef TWILL_VITA_NEON
    neon::Mixer<kSubBlock> mixer;
    if (batch_mixed) cleared = true;
    else
#endif
#ifndef TWILL_VITA_NEON
    if (parallel_mix_ready_) {
      const float* mixed = parallel_mix_.data() + size_t(batch_at) * 2 * kSubBlock;
      float* o = out + 2 * pos;
      for (int i = 0; i < 2 * n; ++i) o[i] = mixed[i];
      for (int t = 0; t < kMaxTracks; ++t)
        peaks[t] = std::max(peaks[t], parallel_peaks_[size_t(batch_at) * kMaxTracks + t]);
      active += parallel_active_[size_t(batch_at)];
    } else
#endif
    for (int k = 0; k < n_jobs_; ++k) {
      const VoiceOut& vo = job_out_[k * batch_size_ + batch_at];
      if (vo.tl < 0) continue;
      if (vo.sends && !cleared) clear_buses();
#ifdef TWILL_VITA_NEON
      mixer.add(vo, n, bus_chorus, bus_delay, bus_reverb);
#else
      float* o = out + 2 * pos;
      for (int i = 0; i < n; ++i) {
        const float l = vo.l[i], r = vo.r[i];
        o[2 * i] += l;
        o[2 * i + 1] += r;
        if (vo.sends) {  // after the track's level and pan
          bus_chorus[2 * i] += l * vo.send_c, bus_chorus[2 * i + 1] += r * vo.send_c;
          bus_delay[2 * i] += l * vo.send_d, bus_delay[2 * i + 1] += r * vo.send_d;
          bus_reverb[2 * i] += l * vo.send_r, bus_reverb[2 * i + 1] += r * vo.send_r;
        }
      }
#endif
      peaks[vo.tl] = std::max(peaks[vo.tl], vo.meter);
      ++active;
    }
#ifdef TWILL_VITA_NEON
    if (!batch_mixed) mixer.write(out + 2 * pos, n);
#endif

#if TWILL_PLUGINS
    // Plugin tracks: what each played for the last plugin block, through the track's level, pan
    // (balance: a plugin is stereo) and sends, with their automation, as a voice is.
    for (int ti = 0; ti < int(snap_->tracks.size()) && ti < kMaxTracks; ++ti) {
      PluginTrack& pt = plugin_[ti];
      if (!pt.inst) continue;
      const TrackMix mix = track_mix(ti, batch_at);
      const float track_level = mix.level, track_pan = mix.pan;
      const float send_c = mix.send_c, send_d = mix.send_d, send_r = mix.send_r;
      const float pan = std::max(-1.0f, std::min(1.0f, track_pan));
      const float gl = (pan > 0 ? 1 - pan : 1) * track_level, gr = (pan < 0 ? 1 + pan : 1) * track_level;
      const int at = int(clock_ % kPluginBlock);
      float* o = out + 2 * pos;
      float& meter = peaks[ti];
      for (int i = 0; i < n; ++i) {
        const float l = pt.out[0][at + i] * gl, r = pt.out[1][at + i] * gr;
        o[2 * i] += l;
        o[2 * i + 1] += r;
        bus_chorus[2 * i] += l * send_c, bus_chorus[2 * i + 1] += r * send_c;
        bus_delay[2 * i] += l * send_d, bus_delay[2 * i + 1] += r * send_d;
        bus_reverb[2 * i] += l * send_r, bus_reverb[2 * i + 1] += r * send_r;
        meter = std::max(meter, std::max(std::fabs(l), std::fabs(r)));
      }
    }
#endif

    // Effects returns. They run every block (their tails keep ringing after a send goes to zero);
    // with nothing sent their output is exactly zero.
    static constexpr float silence[2 * kSubBlock]{};
#ifdef TWILL_VITA_NEON
    if (can_defer && (deferred_grids_ || cleared || effects_->sounding(nullptr, nullptr, nullptr, 0))) {
      if (!cleared) clear_buses();
      deferred_effects_->grids[deferred_grids_++] = DeferredGrid{mix_, pos, n};
    } else
#endif
    {
      effects_->process(mix_, float(tempo()), cleared ? bus_chorus : silence, cleared ? bus_delay : silence,
                        cleared ? bus_reverb : silence, out + 2 * pos, n, snap_->bar_beats);
      finish_master(out + 2 * pos, n, master_peak);
    }
    clock_ += uint64_t(n);
    pos += n;
    if (++batch_at == batch_size_) batch_at = 0;
  }
#ifdef TWILL_VITA_NEON
  if (deferred_grids_) finish_effects(out, master_peak);
#endif
  comp_gr_.store(effects_->gain_reduction_db(), std::memory_order_relaxed);
  for (int t = 0; t < kMaxTracks; ++t)
    if (peaks[t] > track_peak_[t].load(std::memory_order_relaxed)) track_peak_[t].store(peaks[t]);
  if (master_peak > master_peak_.load(std::memory_order_relaxed)) master_peak_.store(master_peak);

  position_.store(Tick(tick_));
  elapsed_ticks_.store(elapsed_, std::memory_order_relaxed);
  active_voices_.store(active * kSubBlock / std::max(1, frames));  // average over the callback
  for (size_t i = 0; i < voices_.size(); ++i) {
    const Voice& v = *voices_[i];
    int32_t z = -1;
    if (v.track >= 0 && v.track < int(snap_->tracks.size()) && v.zone >= 0 && v.instrument == InstrumentType::Sampler) {
      const SnapTrack& t = snap_->tracks[size_t(v.track)];
      if (t.sampler.mode == SamplerMode::Multi && v.zone < int(t.zones.size())) z = (v.track << 20) | t.zones[size_t(v.zone)].index;
    }
    voice_zones_[i].store(z, std::memory_order_relaxed);
  }
#ifdef TWILL_PERF_COUNTERS
  record_trace();
#endif
}

#if TWILL_PLUGINS
// A note on or off for a plugin track, at `sample` on the engine's clock: timed within the plugin
// block being gathered (an off due exactly at its end goes in as its last frame).
void Engine::plugin_event(int track, uint8_t pitch, uint8_t velocity, uint64_t sample) {
  if (track < 0 || track >= kMaxTracks || pitch > 127) return;
  PluginTrack& pt = plugin_[track];
  if (!pt.inst) return;
  if (velocity == 0) {
    if (pt.held[pitch] == 0) return;  // never struck, or already let go
    --pt.held[pitch];
  } else if (pt.held[pitch] < 255) {
    ++pt.held[pitch];
  }
  if (pt.count >= int(sizeof pt.events / sizeof pt.events[0])) return;
  const uint64_t block = clock_ - clock_ % kPluginBlock;
  const uint64_t into = sample > block ? sample - block : 0;
  pt.events[pt.count++] = PluginEvent{uint32_t(std::min<uint64_t>(into, kPluginBlock - 1)), pitch, velocity};
}

// A note now, and its end `gate` samples later (none: a live note, ended by the keyboard).
void Engine::plugin_note(int track, uint8_t pitch, uint8_t velocity, int64_t gate) {
  plugin_event(track, pitch, std::max<uint8_t>(1, velocity), clock_);
  if (gate <= 0) return;
  for (PluginOff& p : plugin_offs_)
    if (p.samples <= 0) {
      p = PluginOff{track, pitch, gate};
      return;
    }
  plugin_event(track, pitch, 0, clock_);  // no room to wait: end it now
}

// Stop: every note a plugin holds let go of.
void Engine::plugins_all_off() {
  for (PluginOff& p : plugin_offs_) p.samples = 0;
  for (int ti = 0; ti < kMaxTracks; ++ti)
    for (int k = 0; k < 128; ++k)
      while (plugin_[ti].held[k]) plugin_event(ti, uint8_t(k), 0, clock_);
}

// The new snapshot's instances, track by track. One that moved to another track takes its notes,
// its pending block and its output with it; one that went is no longer played (the app lets go of
// its notes once nothing plays it: PluginInstance::released).
void Engine::sync_plugins() {
  finish_plugin_task();  // nothing plays an instance while the tracks change
  PluginTrack was[kMaxTracks];
  for (int ti = 0; ti < kMaxTracks; ++ti) was[ti] = plugin_[ti];
  for (int ti = 0; ti < kMaxTracks; ++ti) {
    PluginInstance* inst = nullptr;
    if (ti < int(snap_->tracks.size()) && snap_->tracks[size_t(ti)].instrument == InstrumentType::Plugin)
      inst = snap_->tracks[size_t(ti)].plugin;
    PluginTrack& pt = plugin_[ti];
    if (pt.inst == inst) continue;
    pt = PluginTrack{};
    pt.inst = inst;
    if (!inst) continue;
    for (int from = 0; from < kMaxTracks; ++from)
      if (was[from].inst == inst) {
        pt = was[from];
        for (PluginOff& p : plugin_offs_)
          if (p.track == from && p.samples > 0) p.track = ti;
        break;
      }
  }
  // Notes waiting to end on a track that has no plugin now: gone with it.
  for (PluginOff& p : plugin_offs_)
    if (p.samples > 0 && (p.track < 0 || p.track >= kMaxTracks || !plugin_[p.track].inst)) p.samples = 0;
}

void Engine::run_plugins() {
  if (workers_.empty()) {
    for (PluginTrack& pt : plugin_) {
      if (!pt.inst) continue;
      pt.inst->process(pt.events, pt.count, pt.out[0], pt.out[1], kPluginBlock);
      pt.count = 0;
    }
    return;
  }
  // With helpers: what a helper played of the block before last sounds over the next one, and the
  // block just gathered goes to a helper now, to play alongside the voices. Plugins can take long
  // (and may wait on their own threads); the audio thread renders voices meanwhile instead of
  // waiting. If no helper takes it by the next plugin block, the audio thread plays it then.
  finish_plugin_task();
  bool any = false;
  for (int ti = 0; ti < kMaxTracks; ++ti) {
    PluginTrack& pt = plugin_[ti];
    PluginTask& tk = plugin_task_[ti];
    if (pt.inst && tk.inst == pt.inst) {
      std::copy(tk.out[0], tk.out[0] + kPluginBlock, pt.out[0]);
      std::copy(tk.out[1], tk.out[1] + kPluginBlock, pt.out[1]);
    } else {
      std::fill(pt.out[0], pt.out[0] + kPluginBlock, 0.0f);
      std::fill(pt.out[1], pt.out[1] + kPluginBlock, 0.0f);
    }
    tk.inst = pt.inst;
    tk.count = pt.count;
    std::copy(pt.events, pt.events + pt.count, tk.events);
    pt.count = 0;
    any = any || pt.inst;
  }
  if (!any) return;
  plugin_task_state_.store(1, std::memory_order_seq_cst);
  wake_sleepers();
}

void Engine::run_plugin_task() {
  for (PluginTask& tk : plugin_task_)
    if (tk.inst) tk.inst->process(tk.events, tk.count, tk.out[0], tk.out[1], kPluginBlock);
}

void Engine::finish_plugin_task() {
  const int state = plugin_task_state_.load(std::memory_order_acquire);
  if (state == 0) return;
  int posted = 1;
  if (state == 1 && plugin_task_state_.compare_exchange_strong(posted, 2, std::memory_order_acq_rel)) {
    run_plugin_task();
  } else {
    // A helper is playing it: as render_jobs waits for a voice.
    int spins = 0;
    while (plugin_task_state_.load(std::memory_order_acquire) != 3) {
      if (quit_workers_.load(std::memory_order_relaxed)) break;
      wait_for_workers(spins);
    }
  }
  plugin_task_state_.store(0, std::memory_order_release);
}
#endif

}  // namespace twill
