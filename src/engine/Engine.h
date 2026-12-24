// The audio engine (design §6): a transport on a sample clock, a scheduler that walks each track's
// arrangement, a shared pool of voices (macro oscillator or sampler, each followed by filter, drive
// and amp envelope), and a simple mixer. Each engine renders at its own rate: 48 kHz, or 32 or 24 kHz
// to spend less time. Samples stay at 48 kHz in memory (kSampleRate) and are stepped through faster.
//
// Threads: the UI thread calls submit(), the transport methods and collect_garbage(); the audio
// thread calls render(). They share only lock-free queues and atomics.
#pragma once
#include <atomic>
#ifdef __APPLE__
#include <dispatch/dispatch.h>
#endif
#include <cmath>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

#include "audio/SpscQueue.h"
#include "engine/Dispatch.h"
#include "engine/Effects.h"
#include "engine/PlaitsVoice.h"
#include "engine/Sample.h"
#include "engine/Snapshot.h"
#include "engine/VoiceDsp.h"
#include "platform/Midi.h"
#ifdef TWILL_PERF_COUNTERS
#include "perf/DispatchCapture.h"
#include "perf/RenderTrace.h"
#endif
#if TWILL_PLUGINS
#include "platform/Plugins.h"
#endif

namespace twill {

class PluckSpanBatch;

class Engine {
  friend class PluckSpanBatch;
#ifdef TWILL_PERF_COUNTERS
  friend struct WorkerReplay;
  struct WorkerProbe {
    virtual void park(uint32_t seen) = 0;
    virtual void notify() = 0;
    virtual void empty_queue() = 0;
    virtual void published() = 0;
    virtual void claim(int first, int count) = 0;
    virtual int64_t clock_us(bool poll) = 0;
  };
  WorkerProbe* worker_probe_ = nullptr;
#endif

 public:
  static constexpr int kSampleRate = PlaitsVoice::kSampleRate;
  static constexpr int kSubBlock = PlaitsVoice::kBlockSize;  // scheduling resolution, 0.25 ms at 48 kHz
  // Audio leaves the engine this many frames after the sample clock it was made at (the master
  // limiter's look-ahead); MIDI out waits the same.
  static constexpr int kOutputDelay = Effects::kLimiterDelay;
  static constexpr int kMaxVoices = 256;
#if TWILL_PLUGINS
  // Plugin tracks: their notes are gathered over this long, timed within it, and each plugin plays
  // the whole of it at once at its end, so it sounds this much after the other instruments (2 ms;
  // with helpers twice that, as a helper plays it while the next block is gathered).
  static constexpr int kPluginBlock = 8 * kSubBlock;
#endif

  // For tests: told about every note the scheduler starts. Called on the audio thread.
  struct Observer {
    virtual ~Observer() = default;
    virtual void note_on(int track, uint8_t pitch, uint64_t sample, const MacroParams& params) = 0;
  };

  // max_synth_voices: how many of them may play the macro oscillator at once (it costs far more
  // than playing a sample); 0: as many as there are voices.
  explicit Engine(int max_voices, int max_synth_voices = 0, int sample_rate = kSampleRate);
  int max_voices() const { return max_voices_; }
  int max_synth_voices() const { return max_synth_voices_; }
  static constexpr bool supports_rate(int rate) { return PlaitsVoice::supports_rate(rate); }
  int sample_rate() const { return sample_rate_; }
  // Helper threads that render voices alongside the audio thread, a grid block at a time (none by
  // default). Each sets its own priority with set_priority(real_time): real-time while `follow`
  // says the audio thread is (always, without `follow`), not when it isn't, so a helper can never
  // hold the audio thread off. The sound is the same, sample for sample, with any number of them.
  // Not in the web build.
  void start_workers(int count, void (*set_priority)(bool real_time) = nullptr,
                     const std::atomic<bool>* follow = nullptr, bool batch_voices = false);
  int workers() const { return int(workers_.size()); }
  ~Engine();

  // UI thread.
  void submit(std::unique_ptr<Snapshot> snapshot);  // the audio thread switches to it at once
  void collect_garbage();                            // frees snapshots the audio thread let go of
  void play();
#ifdef TWILL_VITA_DEV
  void limit_next_play(unsigned frames) { next_limit_ = frames; }
  bool benchmark_ready() const { return quiet_callback_.load() >= ready_after_; }
  bool preview_may_read(const SampleData* sample) const {
    return callbacks() < preview_fence_ || active_preview_.load() == sample;
  }
  void finish_dev_block(unsigned frames);
  bool benchmark_done() { return benchmark_done_.exchange(false); }
#endif
  void stop();                                       // stops and silences
  void locate(Tick position);
  // Plays at this tempo instead of the project's (following an external MIDI clock); 0 goes back.
  void set_tempo_override(double bpm);
  // Ticks played since the last play(), however the song position jumped (loops, locates): for
  // keeping in step with an external clock.
  double elapsed_ticks() const { return elapsed_ticks_.load(std::memory_order_relaxed); }
  bool playing() const { return playing_.load(); }
  bool transport_active() const { return play_requested_ || playing(); }
  Tick position() const { return position_.load(); }
  // The revision of the snapshot playing. Once it reaches a snapshot's, no voice uses a sample that
  // snapshot doesn't (voices on samples a new snapshot drops are stopped when it arrives).
  uint64_t playing_revision() const { return revision_.load(); }
  // Audio callbacks so far. Once it has gone up by two, every command sent before has been applied.
  uint64_t callbacks() const { return callbacks_.load(); }
  int active_voices() const { return active_voices_.load(); }
  // The multisample zones sounding on `track` now (indexes in its Multisample's zones), as of the
  // last audio callback; for the sound view's zone map. Any thread.
  void sounding_zones(int track, std::vector<int>& out) const;
  // How many times a note took a voice that was still sounding because every voice was busy (a
  // note or tail cut off). It only goes up.
  uint32_t voices_stolen() const { return voices_stolen_.load(); }
  // Meters: the loudest sample since the last call, per track (after level and pan) and master.
  float take_track_peak(int track) { return track < kMaxTracks ? track_peak_[track].exchange(0) : 0; }
  float take_master_peak() { return master_peak_.exchange(0); }
  float compressor_reduction_db() const { return comp_gr_.load(); }  // the master compressor's, now
  // Audio load: the time a callback takes to make its block, as a share of the time the block lasts
  // (1 = only just in time). Averaged over about a second; the highest since the last take; the
  // highest ever; and how many callbacks took longer than their block lasts (each a dropout).
  float load_average() const { return load_avg_.load(std::memory_order_relaxed); }
  float take_load_peak() { return load_peak_.exchange(0); }
  float load_highest() const { return load_max_.load(std::memory_order_relaxed); }
  uint32_t last_block_us() const { return last_block_us_.load(std::memory_order_relaxed); }
  uint32_t late_blocks() const { return late_.load(std::memory_order_relaxed); }
  // Plays a note on a track now, whether or not the transport is running.
  void audition(int track, uint8_t pitch, float seconds);
  // Plays a sample as it is (the sample browser). The caller keeps it alive until it has finished
  // or preview(nullptr) has been called and a callback has passed.
  void preview(const SampleData* sample);
  // A note played live (a MIDI keyboard): velocity 0 releases it. On MIDI Out tracks it goes
  // straight out.
  void live_note(int track, uint8_t pitch, uint8_t velocity);
  // MIDI the engine wants sent (MIDI Out tracks), oldest first. UI thread.
  // MIDI out, stamped with the sample it belongs to (the engine's clock), oldest first. Each callback
  // also adds an anchor: the sample it started at and the time it ran (steady clock, microseconds),
  // which is how a sender turns samples into times. Read by one thread only.
  struct MidiEvent {
    enum Kind : uint8_t { Message, Now, Anchor } kind = Message;  // Now: a live note, send at once
    uint64_t sample = 0;
    int64_t wall_us = 0;  // anchors only
    MidiMessage m;
  };
  bool pop_midi_out(MidiEvent& e) { return midi_out_.pop(e); }
  void set_observer(Observer* o) { observer_ = o; }  // set before rendering starts
#ifdef TWILL_PERF_COUNTERS
  void set_trace(perf::TraceRecorder* trace) { trace_ = trace; }
  void set_dispatch_recorder(perf::DispatchRecorder* recorder) { dispatch_recorder_ = recorder; }
#endif
  // Offline stems: no master EQ, compressor, level or limiter. Set before rendering starts.
  void set_master_bypass(bool on) { master_bypass_ = on; }
  // Gain before the master limiter, for a device whose output is quiet (App's Output boost); live
  // playback only: offline renders use an engine of their own, at 0 dB. Any thread.
  void set_output_boost_db(float db) { output_boost_.store(std::pow(10.0f, db / 20.0f)); }

  // Audio thread. Interleaved stereo.
  void render(float* out, int frames, bool allow_workers = true);

 private:
  struct Command {
    enum Kind : uint8_t { Play, Stop, Locate, Audition, Preview, LiveOn, LiveOff, Tempo } kind;
    int track;
    uint8_t pitch;
    double value;
    const SampleData* sample;
  };
  struct Voice {
    explicit Voice(int sample_rate) : synth(sample_rate) {}
    int track = -1;            // -1: free
    InstrumentType instrument = InstrumentType::Macro;
    Note note;                 // the note playing (pitch, velocity, parameter locks)
    float gain = 1;
    float pan_cache_arg = 0, pan_cache_cos = 0, pan_cache_sin = 0;
    bool pan_cache_valid = false;
    int64_t gate = 0;          // samples until note off; 0 once released
    uint64_t started = 0;      // sample clock at note on, for stealing the oldest
    uint64_t released = 0;     // sample clock at note off, to tell a note that ends where the next begins
    Adsr env;
    ToneStage tone;
    // Modulators. A legato note carries them on from the note before.
    uint64_t mod_started = 0;  // sample clock the modulator envelopes run from
    float mod_phase[kModulators] = {};
    float mod_random[kModulators] = {};
    float mod_out[kModulators] = {};
    int mod_age[kModulators] = {};
    // Macro oscillator.
    PlaitsVoice synth;
    MacroParams params;
    float glide_note = 60;     // the pitch, sliding towards pitch_target when gliding
    float pitch_target = 60;
    float wave_phase = 0, wave_step = 0, wave_note = -1000;
    int quiet = 0;             // consecutive quiet grid blocks after release
    int settled = 0;
    bool asleep = false;
    float block_peak = 0;      // loudest sample so far in the current grid block
    float block_low = 0, block_high = 0;
    float residue_low = 0, residue_high = 0;
    float last_peak = 0;       // the loudest sample in the last whole grid block
    // Sampler.
    const SampleData* sample = nullptr;
    double pos = 0, inc = 1, base_inc = 1;
    int dir = 1;
    int begin = 0, end = 0, loop_a = 0, loop_b = 0;
    LoopMode loop = LoopMode::Off;
    int xfade = 0;             // a multisample zone's loop crossfade, frames
    bool xfade_linear = false;
    bool done = false;
    float pan = 0;             // kit slot pan
    float send_add[3] = {};    // kit slot sends (chorus, delay, reverb), added to the track's
    int choke = 0;
    bool live = false;         // held by a live note: released by live_note(.., 0), not a timer
    bool one_shot = false;     // a kit drum: plays to the end of its sample, whatever the note length
    float fade = 1;            // a kit slot's decay: the level now, and its fall per grid block
    float fade_per_block = 1;
    int zone = -1;             // a multisample's: its zone in the snapshot track's zones
    int cut_left = 0;          // cut off for a new note: samples of its fade-out to go (0: not cut)
  };

  void apply_command(const Command& c);
  // Starts the notes whose start falls in [t0, t1) ticks, at the current sub-block. A track with a
  // timing (SnapTrack::timing_ms) looks that much later or earlier in the song, wrapping at the loop.
  void schedule(double t0, double t1);
  void schedule_track(int track, double t0, double t1, double tps);
  void start_note(int track, const Note& n, double tps);
  void start_voice(Voice& v, int track, const Note& n, int64_t gate, bool legato, int zone = -1);
  bool start_sampler(Voice& v, const SnapTrack& t, const Note& n, int zone);
  // A multisample's note: a voice for each zone it plays (layers, a round robin's turn), the track's
  // polyphony counted in notes. True if it's a multisample track (whether or not anything played).
  bool start_multi(int track, const SnapTrack& t, const Note& n, int64_t gate, bool live);
  void render_sampler(Voice& v, float* l, float* r, int n);
  __attribute__((noinline)) void render_sampler_frame(Voice& v, float& l, float& r);
  void update_modulators(Voice& v, const SnapTrack& t, uint64_t clock);
  // A voice's grid block, ready to be added up: its samples after the track's level and pan, its
  // sends and its meter's track.
  struct VoiceOut {
    float l[kSubBlock], r[kSubBlock];
    float send_c = 0, send_d = 0, send_r = 0;
    bool sends = false;
    int tl = 0;
    float meter = 0;
  };
  int batch_size_ = 1;
  bool batch_voices_ = false;
  bool* note_probe_ = nullptr;
  int span_length(int frames, bool playing, double tps);
  static constexpr int kSpanRows = 86;
  bool moving_ = false;
  bool mix_moves_ = false;
  std::vector<float> mod_rows_;
  int prepare_rows(int grids, bool playing, double tps);
  bool voice_modulator_wraps() const;
  void store_modulators(int vi, int row);
  int steady_until(int vi, int row) const;
  bool timbre_moves_only(int track) const;
  bool mixer_moves(int track) const;
  static constexpr int kHoldGrids = 32;
  float lfo_steps_[kMaxTracks][kModulators] = {};
  void refresh_lfo_steps();
  void set_mix(int row);
  struct TrackMix {
    float level, pan, send_c, send_d, send_r;
  };
  TrackMix track_mix(int track, int row) const;
  static constexpr int kCutReserve = 2;
  void prepare_voices(bool grid_start, float glide_step);
  void prepare_controls(int vi, const Voice& v, const SnapTrack& t, bool grid_start, float glide_step, int row);
  MacroParams prepared_macro_params(int vi, float note);
  void render_voices(int n, bool grid_start, bool grid_end, float glide_step);
#ifdef TWILL_VITA_NEON
  static constexpr int kGroupSlots = kMaxVoices + kCutReserve;
  struct Group {
    int first[4];
    int count;
  };
  Group groups_[kGroupSlots];
  int grouped_ = 0;
  bool span_sends() const;
  bool mix_dry_span(float* out, float* peaks, float& master_peak, int& active);
  void pack_groups();
  int task_count() const { return grouped_ ? grouped_ : n_jobs_; }
#else
  int task_count() const { return n_jobs_; }
#endif
  void render_task(int k, int n, bool grid_start, bool grid_end, float glide_step);
  void render_span(int k, int n, bool grid_start, bool grid_end, float glide_step, int start = 0);
  void render_steady(int k, int n, bool grid_start, bool grid_end, float glide_step, int start, int limit, int origin);
  static constexpr int kMaxPlanLanes = 8;
  static constexpr float kLastBit = 1.01f / 32768;
#ifndef TWILL_VITA_NEON
  struct SubdivisionTask {
    int task = 0;
    int block_start = 0;
    int block_count = 0;
  };
  bool subdivision_eligible() const;
  void render_subdivision_jobs(int n, bool grid_start, bool grid_end, float glide_step);
  void run_subdivision_helper(int lane, uint64_t generation);
  void render_parallel_mix_tile(int block_start, int block_count);
  std::vector<SubdivisionTask> plan_voice_lanes_[kMaxPlanLanes];
  std::vector<SubdivisionTask> plan_mix_lanes_[kMaxPlanLanes];
  bool parallel_mix_ready_ = false;
  uint64_t plan_generation_ = 0;
  std::atomic<uint64_t> plan_lane_generation_[kMaxPlanLanes] = {};
  std::atomic<uint64_t> plan_phase1_ready_{0};
  std::atomic<int> plan_phase0_done_{0};
  std::atomic<int> plan_phase1_done_{0};
  std::vector<float> parallel_mix_;
  std::vector<float> parallel_peaks_;
  std::vector<int> parallel_active_;
#endif
  void estimate_task_costs(int tasks);
  int voice_cost(int job) const;
#ifdef TWILL_PERF_COUNTERS
  void record_dispatch(int tasks);
#endif
  struct PreparedVoice {
    MacroSettings macro;
    ToneSettings tone;
    float pitch_offset = 0;
    MacroParams macro_params;
    float macro_note = 0;
    ToneFilterCoefficients filter;
    bool macro_valid = false;
    bool filter_valid = false;
  };
  bool decayed(const Voice& v, const PreparedVoice& pc, bool ending, float limit) const;
  uint64_t grid_clock() const {
#ifdef TWILL_VITA_DEV
    return clock_ - grid_origin_;
#else
    return clock_;
#endif
  }
  void watch_residue(Voice& v, const VoiceOut& out, float gain, int n, bool grid_start);
  bool near_silent(const Voice& v, float peak) const {
    return peak <= kLastBit * v.tone.quiet_gain() && (v.tone.driven() || excess_gain_ > 1);
  }
  bool leftover(Voice& v, const PreparedVoice& pc, float gain) const;
  float drive_gain(const Voice& v) const;
  float resonance_gain(const Voice& v) const;
  float ringing(Voice& v) const;
  bool envelope_over(Voice& v, float gain) const;
  float envelope_floor(const Voice& v) const;
  void finish_grid(Voice& v, const PreparedVoice& pc, float peak, int n, uint64_t at);
  struct ControlCacheEntry {
    bool valid = false;
    uint32_t hash = 0;
    MacroSettings base_macro;
    ToneSettings base_tone;
    int lane_count = 0;
    LaneValue lanes[kMaxLanesPerClip];
    uint8_t lock_count = 0;
    ParamLock locks[kMaxLocksPerNote];
    MacroSettings macro;
    ToneSettings tone;
  };
  struct FilterCacheEntry {
    bool valid = false;
    uint32_t hash = 0;
    ToneFilterCoefficients coeff;
  };
  struct MacroCacheEntry {
    bool valid = false;
    uint32_t hash = 0;
    MacroSettings macro;
    int amp_mode = 0;
    float note = 0;
    MacroParams params;
  };
  std::vector<PreparedVoice> prepared_;
  std::vector<ControlCacheEntry> control_cache_;
  std::vector<FilterCacheEntry> filter_cache_;
  std::vector<MacroCacheEntry> macro_cache_;
  // The voices sounding in the grid block being rendered (indices into voices_) and their output.
  std::vector<int> jobs_;
  std::vector<VoiceOut> job_out_;
  std::vector<int> task_costs_, task_order_, ordered_costs_;
  int n_jobs_ = 0;
  // Sharing the voices out. Per grid block the audio thread sets the block's details (job_n_ ...),
  // resets job_done_ and publishes job_state_: the block's number, its job count and the next job
  // to take. A thread takes job k by changing (block, count, k) to (block, count, k + 1); that only
  // succeeds while the block is still the one it read the details for, as the audio thread changes
  // nothing until every job is done. So a thread late from the block before can't take a job of
  // this one by mistake, or lose one.
  void render_jobs();
  void claim_jobs();
#ifdef TWILL_VITA_NEON
  enum class BatchPhase { Voices, Mix, Effects };
  void dispatch_batch(BatchPhase phase);
  void run_batch_lane();
  void render_mix_tile(int tile, int start, int end);
  void collect_mix_tiles(float* peaks, int& active);
  bool mix_wet_span(float* out, int pos, float* peaks, int& active);
  void run_effects();
  void finish_effects(float* out, float& master_peak);
  static constexpr int kDeferredFrames = 1024;
  static constexpr int kDeferredGrids = kDeferredFrames / kSubBlock + 3;
  enum EffectLaneId { kReverbLane, kDelayLane, kChorusLane, kEffectLanes };
  struct alignas(64) EffectLane {
    float send[2 * (kDeferredFrames + kSubBlock)];
    float wet[2 * (kDeferredFrames + kSubBlock)];
    bool played[kDeferredGrids];
  };
  struct DeferredGrid {
    MixSettings mix;
    int pos = 0, frames = 0;
  };
  struct DeferredEffects {
    EffectLane lanes[kEffectLanes];
    DeferredGrid grids[kDeferredGrids];
  };
  std::unique_ptr<DeferredEffects> deferred_effects_;
  int deferred_grids_ = 0;
  float* wet_out_ = nullptr;
  int wet_pos_ = 0;
#endif
  void finish_master(float* block, int n, float& master_peak);
  void worker_main(void (*set_priority)(bool), const std::atomic<bool>* follow, int lane);
  bool work_waiting() const;
  void wake_sleepers();
  void request_worker_stop();
  alignas(64) std::atomic<uint32_t> sleepers_{0};
  std::atomic<uint32_t> wake_epoch_{0};
#ifdef __vita__
  int wake_flag_ = -1;
#elif defined(__APPLE__)
  dispatch_semaphore_t wake_signals_[kMaxPlanLanes] = {};
#endif
  std::vector<std::thread> workers_;
  std::atomic<int> job_n_{0};  // (atomic only because a late thread may read them as they change)
  std::atomic<bool> job_grid_start_{false}, job_grid_end_{false};
  std::atomic<float> job_glide_{0};
  alignas(64) std::atomic<uint64_t> job_state_{0};  // block << 32 | count << 16 | next
  alignas(64) std::atomic<int> job_done_{0};
#ifdef TWILL_VITA_NEON
  BatchPhase batch_phase_ = BatchPhase::Voices;
  static constexpr uint32_t kBatchHelpers = 0x7f, kBatchOpen = 0x80, kBatchStep = 0x100;
  static constexpr int kMaxMixTiles = 2 * kMaxPlanLanes;
  alignas(64) std::atomic<int> next_batch_task_{0};
  std::atomic<int> next_effect_{0};
  alignas(64) std::atomic<uint32_t> batch_gate_{0};
  bool batch_unseen(uint32_t gate, uint32_t seen) const {
    return (gate & kBatchOpen) && gate / kBatchStep != seen;
  }
  bool join_batch(uint32_t& seen);
  int mix_tiles() const { return 2 * (1 + int(workers_.size())); }
  std::vector<float> parallel_mix_;
  std::vector<float> parallel_mix_peaks_;
  std::vector<float> parallel_tile_peaks_;
  std::vector<int> parallel_tile_active_;
  bool mix_parallel_ok_ = false;
#endif
  alignas(64) std::atomic<bool> in_callback_{false};
  std::atomic<bool> quit_workers_{false};
  // LFOs that don't restart with each note: one phase per track, a grid block at a time.
  void update_track_lfos(bool playing, double tick);
  float lfo_hz_now(const Modulator& m) const;  // at the current tempo, when synced
  const SnapClip* lanes_at(int track, double tick, Tick& clip_tick) const;
  bool update_lanes(double tick, int row);
  // A voice for a new note. A track's polyphony (t.voices) counts its notes; in a kit it counts
  // each drum's own, so drums never cut each other off.
  Voice* allocate(int track, const SnapTrack& t, uint8_t pitch);
  // A free voice, else the oldest released, else the oldest of all. For a macro note with the
  // synth voices all in use, one of those instead.
  Voice* any_voice(bool synth);
  // A note cut off for a new one (a track's polyphony, the voice pool, a drum hit again) fades out
  // over cut_samples_ on its own voice, while the new note starts at once on another: no click.
  // kCutReserve voices beyond the pool are kept for these fades, so there is one even when every
  // voice is in use.
  const int sample_rate_;
  const int cut_samples_;  // 5 ms
  const int quiet_blocks_;
  const int settle_blocks_;
  const uint64_t ring_samples_;
  const double sample_step_;
  const float glide_step_;
  void cut(Voice& v);
  int max_voices_ = 1;
  int max_synth_voices_ = 0;
  // Round robins: each preset group's turn, and the zone a random one played last, per track.
  static constexpr int kSeqGroups = 32;
  int seq_turn_[kMaxTracks][kSeqGroups] = {};
  int seq_last_[kMaxTracks][kSeqGroups] = {};
  void release(Voice& v, uint64_t at);
  void release_all();
  void midi_note(const SnapTrack& t, uint8_t pitch, uint8_t velocity, int64_t gate);
  void midi_out(const MidiMessage& m, uint64_t sample) { midi_out_.push(MidiEvent{MidiEvent::Message, sample, 0, m}); }
  void flush_midi_notes();
  // MIDI Out controllers: lanes send a value when it changes; a note's lock holds the value it
  // sets for as long as the note lasts.
  void send_cc(int track, int which, int value);
  void update_midi_cc(int row);
  void reset_midi_cc();

  // Shared.
#ifdef TWILL_VITA_DEV
  std::unique_ptr<Snapshot> deferred_;
#endif
  std::atomic<Snapshot*> incoming_{nullptr};
  SpscQueue<Snapshot*, 64> outgoing_;
  SpscQueue<Command, 64> commands_;
  SpscQueue<MidiEvent, 1024> midi_out_;
#ifdef TWILL_VITA_DEV
  unsigned next_limit_ = 0, remaining_ = 0;
  uint64_t ready_after_ = 1, preview_fence_ = 0, grid_origin_ = 0;
  std::atomic<const SampleData*> active_preview_{nullptr};
  std::atomic<uint64_t> quiet_callback_{0};
  std::atomic<bool> benchmark_done_{false};
  std::atomic<bool> play_requested_{false};
#else
  bool play_requested_ = false;
#endif
  std::atomic<bool> playing_{false};
  std::atomic<Tick> position_{0};
  std::atomic<uint64_t> revision_{0};
  std::atomic<uint64_t> callbacks_{0};
  std::atomic<double> elapsed_ticks_{0};
  std::atomic<int> active_voices_{0};
  // Per voice, what sounding_zones() reads: track << 20 | zone index, or -1.
  std::unique_ptr<std::atomic<int32_t>[]> voice_zones_;
  std::atomic<uint32_t> voices_stolen_{0};
  std::atomic<float> track_peak_[kMaxTracks] = {};
  std::atomic<float> master_peak_{0};
  std::atomic<float> comp_gr_{0};
  std::atomic<float> load_avg_{0}, load_peak_{0}, load_max_{0};
  std::atomic<uint32_t> last_block_us_{0};
  std::atomic<uint32_t> late_{0};
  void render_block(float* out, int frames, int64_t wall_us);
  Observer* observer_ = nullptr;
#ifdef TWILL_PERF_COUNTERS
  perf::TraceRecorder* trace_ = nullptr;
  perf::DispatchRecorder* dispatch_recorder_ = nullptr;
#endif

  // Audio thread.
  Snapshot* snap_ = nullptr;
  float track_lfo_phase_[kMaxTracks][kModulators] = {};
  float track_lfo_random_[kMaxTracks][kModulators] = {};
  std::vector<std::unique_ptr<Voice>> voices_;
  double tick_ = 0;            // transport position, in ticks
  double anchor_tick_ = 0;     // tick_ = anchor_tick_ + (clock_ - anchor_clock_) * ticks per sample
  uint64_t anchor_clock_ = 0;
  // For tracks played early or late: where playback last started (Play or Locate), whether the first
  // grid block from there is still to come (an early track's notes just after the start play at once),
  // and whether the loop has wrapped since (a late track's notes from the loop's end play after the wrap;
  // before it, nothing from before the start plays).
  double started_at_ = 0;
  bool first_block_ = false;
  bool looped_ = false;
  uint64_t clock_ = 0;         // samples rendered since start
  uint32_t rng_ = 0x2545F491;  // for note probability; fixed seed so renders repeat exactly
  std::unique_ptr<Effects> effects_;
  bool master_bypass_ = false;
  std::atomic<float> output_boost_{1.0f};
  float post_gain_ = 1, excess_gain_ = 1, envelope_floor_ = Adsr::kSilence;
  const SampleData* preview_ = nullptr;
  int preview_pos_ = 0;
  double preview_at_ = 0;
  // Automation: each track's lane values at the current block (none while stopped).
  // MIDI Out notes waiting for their note off.
  struct PendingOff {
    uint8_t status = 0, pitch = 0;
    int64_t samples = 0;
  };
  PendingOff pending_offs_[64] = {};
  int pending_count_ = 0;
#if TWILL_PLUGINS
  // Plugin tracks (audio thread): each one's notes for the block being gathered, and what it played
  // for the last, which sounds over this one. A plugin moved to another track keeps all of it.
  struct PluginTrack {
    PluginInstance* inst = nullptr;
    PluginEvent events[256];
    int count = 0;
    float out[2][kPluginBlock] = {};
    uint8_t held[128] = {};  // notes on, not yet off (a count: a note can be struck again while held)
  };
  PluginTrack plugin_[kMaxTracks];
  struct PluginOff {
    int track = -1;
    uint8_t pitch = 0;
    int64_t samples = 0;
  };
  PluginOff plugin_offs_[256] = {};
  void plugin_event(int track, uint8_t pitch, uint8_t velocity, uint64_t sample);
  void plugin_note(int track, uint8_t pitch, uint8_t velocity, int64_t gate);  // gate 0: held (live)
  void plugins_all_off();
  void sync_plugins();  // after a new snapshot: each track's instance, its state following it
  void run_plugins();   // at a plugin block's start: the last one played
  // With helpers, the plugins play a block on one of them while the next is gathered and the voices
  // render, and it sounds a block later (2 ms more): `plugin_task_` holds what is posted to it.
  struct PluginTask {
    PluginInstance* inst = nullptr;
    PluginEvent events[256];
    int count = 0;
    float out[2][kPluginBlock] = {};
  };
  PluginTask plugin_task_[kMaxTracks];
  alignas(64) std::atomic<int> plugin_task_state_{0};  // 0 none, 1 posted, 2 taken, 3 done
  void run_plugin_task();
  void finish_plugin_task();  // waits for it, or plays it here if no helper took it
#endif
  double next_midi_clock_ = 0;  // the sample of the next MIDI clock while playing
  int16_t cc_sent_[kMaxTracks][2] = {};       // the last value sent; -1: none since play
  uint64_t cc_held_until_[kMaxTracks][2] = {};  // a note's lock holds the value until this sample
  const SnapClip* lane_clips_[kMaxTracks] = {};
  ParamId lane_ids_[kMaxTracks][kMaxLanesPerClip] = {};
  float lane_held_[kMaxTracks][kMaxLanesPerClip] = {};
  int lane_ages_[kMaxTracks][kMaxLanesPerClip] = {};
  float lane_values_[kMaxTracks][kMaxLanesPerClip][kSpanRows] = {};
  MixSettings mix_;          // the project's master and effects, with automation on top
  double tempo_override_ = 0;
  double tempo() const { return tempo_override_ > 0 ? tempo_override_ : double(snap_->tempo); }
  double elapsed_ = 0;       // elapsed_ticks_, on the audio thread
  int lane_counts_[kMaxTracks] = {};
};

}  // namespace twill
