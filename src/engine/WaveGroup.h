#pragma once
#include <type_traits>
#include "plaits/dsp/voice.h"
#include "engine/Neon.h"

namespace twill {
struct WaveState {
  bool unmodulated = true;
  bool cached = false;
  neon::Four fx, fy, fz, held_gain, held_cutoff;
  const int16_t* corners[8][4];
  bool same;
  bool blended = false, shared = false;
  static constexpr int kPoints = 132;
  static constexpr int kRunBlocks = 8;
  alignas(16) float blend[4][2 * kPoints];
};
}

namespace plaits {
using WaveFour = twill::neon::Four;

template <bool Factory>
__attribute__((always_inline)) static inline WaveFour render_corner3(
    const int16_t* const (&corners)[8][4], int corner, int i0, int i1, int i2,
    const WaveFour& f) {
  int16x4_t a = vld1_s16(corners[corner][0] + i0);
  int16x4_t b = vld1_s16(corners[corner][1] + i1);
  int16x4_t c = vld1_s16(corners[corner][2] + i2);
  return twill::neon::cubic<Factory>(a, b, c, c, f);
}

template <bool Factory>
__attribute__((always_inline)) static inline WaveFour render_plane3(
    const int16_t* const (&corners)[8][4], int offset, int i0, int i1, int i2,
    const WaveFour& fx, const WaveFour& fy, const WaveFour& f) {
  WaveFour a = render_corner3<Factory>(corners, offset + 0, i0, i1, i2, f);
  WaveFour b = render_corner3<Factory>(corners, offset + 1, i0, i1, i2, f);
  WaveFour c = render_corner3<Factory>(corners, offset + 2, i0, i1, i2, f);
  WaveFour d = render_corner3<Factory>(corners, offset + 3, i0, i1, i2, f);
  WaveFour u = a + (b - a) * fx, v = c + (d - c) * fx;
  return u + (v - u) * fy;
}

struct WaveGroup : twill::WaveState {
  using F = twill::neon::Four;

  struct Filter {
    F band, low;
    F run(F in, F g, F r, F h) {
      F high = (in - r * band - g * band - low) * h;
      F bp = g * high + band;
      band = g * high + bp;
      F lp = g * bp + low;
      low = g * bp + lp;
      return lp;
    }
  };

  static F product(F a, F b) {
    float32x4_t result = vmulq_f32(a.v, b.v);
    asm("" : "+w"(result));
    return result;
  }

  __attribute__((always_inline)) static F hermite(const float* const* wave, uint64_t near, uint64_t far, F f) {
    const auto ab = vtrnq_f32(vld1q_f32(wave[0] + 2 * uint32_t(near)), vld1q_f32(wave[1] + 2 * uint32_t(near >> 32)));
    const auto cd = vtrnq_f32(vld1q_f32(wave[2] + 2 * uint32_t(far)), vld1q_f32(wave[3] + 2 * uint32_t(far >> 32)));
    const F from(vcombine_f32(vget_low_f32(ab.val[0]), vget_low_f32(cd.val[0])));
    const F leaving(vcombine_f32(vget_low_f32(ab.val[1]), vget_low_f32(cd.val[1])));
    const F to(vcombine_f32(vget_high_f32(ab.val[0]), vget_high_f32(cd.val[0])));
    const F arriving(vcombine_f32(vget_high_f32(ab.val[1]), vget_high_f32(cd.val[1])));
    const F line = to - from, bend = leaving - line, cube = bend + (arriving - line), square = cube + bend;
    return product(product(product(cube, f) - square, f) + leaving, f) + from;
  }

  __attribute__((noinline)) void blend_waves(int count) {
    shared = true;
    for (int k = 1; k < count; ++k) {
      shared &= fx[k] == fx[0] && fy[k] == fy[0] && (same || fz[k] == fz[0]);
      for (int c = 0; c < 8; ++c) shared &= corners[c][k] == corners[c][0];
    }
    for (int k = 0; k < (shared ? 1 : count); ++k) {
      const float x1 = fx[k], y1 = fy[k], z1 = same ? 0 : fz[k];
      const float w[8] = {(1 - x1) * (1 - y1) * (1 - z1), x1 * (1 - y1) * (1 - z1), (1 - x1) * y1 * (1 - z1),
                          x1 * y1 * (1 - z1), (1 - x1) * (1 - y1) * z1, x1 * (1 - y1) * z1, (1 - x1) * y1 * z1,
                          x1 * y1 * z1};
      const float32x4_t half = vdupq_n_f32(0.5f);
      float32x4_t older = vdupq_n_f32(0), newer = older;
      for (int at = 0; at <= kPoints; at += 4) {
        float32x4_t sum = vdupq_n_f32(0);
        if (at < kPoints) {
          sum = vmulq_n_f32(vcvtq_f32_s32(vmovl_s16(vld1_s16(corners[0][k] + at))), w[0]);
          for (int c = 1; c < (same ? 4 : 8); ++c)
            sum = vmlaq_n_f32(sum, vcvtq_f32_s32(vmovl_s16(vld1_s16(corners[c][k] + at))), w[c]);
        }
        older = newer, newer = sum;
        if (at == 0) continue;
        const float32x4_t value = vextq_f32(older, newer, 1);
        const float32x4_t slope = vmulq_f32(vsubq_f32(vextq_f32(older, newer, 2), older), half);
        const auto pairs = vzipq_f32(value, slope);
        vst1q_f32(blend[k] + 2 * at - 8, pairs.val[0]);
        vst1q_f32(blend[k] + 2 * at - 4, pairs.val[1]);
      }
    }
    blended = true;
  }

  static bool settled(const Voice& v, float trigger) {
    if (v.lpg_envelope_.ramp_up_ || v.trigger_state_ != (trigger > 0.3f)) return false;
    const auto& line = v.trigger_delay_line_;
    return std::all_of(line, line + kMaxTriggerDelay, [&](float x) { return x == trigger; });
  }

  static constexpr int kFrames = int(kBlockSize);
  struct alignas(16) Lanes {
    float32x4_t prev, diff, gain, ramp, cutoff, band, low, bleed;
    float32x4_t band_band, band_low, band_in, low_band, low_low, low_in;
  };

  __attribute__((noinline)) static F read_waves(const float* const* waves, F start, F step, float (*out)[4],
                                                int frames) {
    const float* const wave[4] = {waves[0], waves[1], waves[2], waves[3]};
    const float32x4_t top = vdupq_n_f32(128.0f);
    float32x4_t at = start.v;
    auto locate = [&](uint64_t& ab, uint64_t& cd) __attribute__((always_inline)) {
      at = vaddq_f32(at, step.v);
      at = vsubq_f32(at, vreinterpretq_f32_u32(vandq_u32(vcgeq_f32(at, top), vreinterpretq_u32_f32(top))));
      const int32x4_t whole = vcvtq_s32_f32(at);
      const uint64x2_t pairs = vreinterpretq_u64_s32(whole);
      ab = vgetq_lane_u64(pairs, 0), cd = vgetq_lane_u64(pairs, 1);
      return F(vsubq_f32(at, vcvtq_f32_s32(whole)));
    };
    do {
      uint64_t ab, cd, ef, gh;
      const F first = locate(ab, cd);
      const F second = locate(ef, gh);
      vst1q_f32(out[0], hermite(wave, ab, cd, first).v);
      vst1q_f32(out[1], hermite(wave, ef, gh, second).v);
      out += 2;
    } while (frames -= 2);
    return at;
  }

  __attribute__((noinline)) static void smooth_edges(Lanes& s, float (*mono)[4]) {
    float32x4_t prev = s.prev, gain = s.gain;
    F diff = s.diff;
    const F cutoff = s.cutoff;
    const float32x4_t ramp = s.ramp;
    const float* const end = mono[kFrames];
    do {
      const float32x4_t mix = vld1q_f32(mono[0]), next = vld1q_f32(mono[1]);
      const F rise = vsubq_f32(mix, prev), after = vsubq_f32(next, mix);
      gain = vaddq_f32(gain, ramp);
      diff = diff + product(rise - diff, cutoff);
      const F first = product(diff, gain);
      gain = vaddq_f32(gain, ramp);
      diff = diff + product(after - diff, cutoff);
      prev = next;
      vst1q_f32(mono[0], first.v);
      vst1q_f32(mono[1], product(diff, gain).v);
      mono += 2;
    } while (mono[0] != end);
    s.prev = prev, s.gain = gain, s.diff = diff.v;
  }

  __attribute__((noinline)) static F close_gate(Lanes& s, float (*mono)[4]) {
    F band = s.band, low = s.low;
    float32x4_t largest = vdupq_n_f32(0);
    const F band_band = s.band_band, band_low = s.band_low, band_in = s.band_in;
    const F low_band = s.low_band, low_low = s.low_low, low_in = s.low_in, bleed = s.bleed;
    const float* const end = mono[kFrames];
    do {
      const F in = vld1q_f32(mono[0]);
      const F band_a = product(band, band_band), band_b = product(low, band_low);
      const F low_a = product(band, low_band), low_b = product(low, low_low);
      const F band_c = product(in, band_in), low_c = product(in, low_in), before = low;
      band = (band_a - band_b) + band_c;
      low = (low_a + low_b) + low_c;
      const F smooth = before + low;
      const F out = smooth + product(in - smooth, bleed);
      largest = vmaxq_f32(largest, vabsq_f32(out.v));
      vst1q_f32(mono[0], out.v);
      ++mono;
    } while (mono[0] != end);
    s.band = band.v, s.low = low.v;
    return largest;
  }

  template <int count>
  __attribute__((noinline)) static void spread(const float (*mono)[4], const float* gl, const float* gr,
                                               float* const* left, float* const* right) {
    const float32x4_t gains_left = vld1q_f32(gl), gains_right = vld1q_f32(gr);
    const auto a = vget_low_f32(gains_left), b = vget_high_f32(gains_left);
    const auto c = vget_low_f32(gains_right), d = vget_high_f32(gains_right);
#pragma GCC unroll 1
    for (int at = 0; at < kFrames; at += 4) {
      const float32x4x4_t rows = vld4q_f32(mono[at]);
      vst1q_f32(left[0] + at, vmulq_lane_f32(rows.val[0], a, 0));
      vst1q_f32(right[0] + at, vmulq_lane_f32(rows.val[0], c, 0));
      if (count > 1) {
        vst1q_f32(left[1] + at, vmulq_lane_f32(rows.val[1], a, 1));
        vst1q_f32(right[1] + at, vmulq_lane_f32(rows.val[1], c, 1));
      }
      if (count > 2) {
        vst1q_f32(left[2] + at, vmulq_lane_f32(rows.val[2], b, 0));
        vst1q_f32(right[2] + at, vmulq_lane_f32(rows.val[2], d, 0));
      }
      if (count > 3) {
        vst1q_f32(left[3] + at, vmulq_lane_f32(rows.val[3], b, 1));
        vst1q_f32(right[3] + at, vmulq_lane_f32(rows.val[3], d, 1));
      }
    }
  }

  template <int count>
  __attribute__((noinline)) void run(Voice** voices, int grids, const float* gl, const float* gr,
                                     float* (*left)[4], float* (*right)[4], float (*peak)[4]) {
    if (!blended) blend_waves(count);
    constexpr int last = count - 1;
    const F one = 1.0f;
    const float* wave[4];
    for (int k = 0; k < 4; ++k) wave[k] = blend[shared ? 0 : std::min(k, last)];
    auto gather = [&](auto fn) { return F(fn(*voices[0]), fn(*voices[1 < last ? 1 : last]),
                                          fn(*voices[2 < last ? 2 : last]), fn(*voices[last])); };
    F state = gather([](Voice& v) { return v.lpg_envelope_.vactrol_state_; });
    const F decay = gather([](Voice& v) { return v.held_.decay; });
    const F tail = gather([](Voice& v) { return v.held_.tail; });
    const F colour = gather([](Voice& v) { return v.held_.colour; });
    const F colour_square = colour * colour;
    const F keep = 1.0f - decay - tail;
    const float period = PLAITS_SAMPLE_RATE != 48000 ? kPeriodRatio : 1.0f;
    const F frequency_base = (0.003f + colour * 0.04f) * period, frequency_scale = 0.3f * period;
    const F unit = held_gain * (1.0f / 32768.0f);
    const F full = gather([](Voice& v) {
      return v.wavetable_engine_.post_processing_settings.out_gain * -32767.0f;
    }) * unit;
    Lanes lanes;
    lanes.gain = (gather([](Voice& v) { return v.out_post_processor_.lpg_.previous_gain_; }) * unit).v;
    lanes.prev = gather([](Voice& v) { return v.wavetable_engine_.diff_out_.previous_; }).v;
    lanes.diff = gather([](Voice& v) { return v.wavetable_engine_.diff_out_.lp_; }).v;
    lanes.band = (gather([](Voice& v) { return v.out_post_processor_.lpg_.filter_.band_state(); }) * (1.0f / 32768.0f)).v;
    lanes.low = (gather([](Voice& v) { return v.out_post_processor_.lpg_.filter_.low_state(); }) * (0.5f / 32768.0f)).v;
    lanes.cutoff = held_cutoff.v;
    constexpr int kLongest = twill::WaveState::kRunBlocks * kFrames;
    alignas(32) float mono[kLongest][4];
    const F p = read_waves(wave, gather([](Voice& v) { return v.wavetable_engine_.phase_; }) * 128.0f,
                           gather([](Voice& v) { return v.wavetable_engine_.previous_f0_; }) * 128.0f, mono,
                           grids * kFrames);
    F frequency, bleed, g, h, loudest = 0.0f;
    F fading = gather([](Voice& v) { return v.decay_envelope_.value_; });
    const F fade = 1.0f - 2.0f * decay;
    constexpr float kResonance = 1.0f / 0.4f;
    for (int grid = 0; grid < grids; ++grid) {
      const F square = product(state, state), falling = one - state;
      const F fourth = product(square, square);
      const F fall2 = product(falling, falling);
      const F envelope = product(state, keep) + product(product(fourth, tail), state);
      frequency = frequency_base + product(fourth, frequency_scale);
      bleed = product(product(fall2, one - colour) + colour, colour_square);
      state = envelope;
      g = product(frequency, F(M_PI_F) + product(product(frequency, frequency), F(3.736e-01f * M_PI_POW_3)));
      const F resonance = g + F(kResonance), below = one + product(g, resonance);
      h = vrecpeq_f32(below.v);
      h = product(h, vrecpsq_f32(below.v, h.v));
      h = product(h, vrecpsq_f32(below.v, h.v));
      const F gh = product(g, h), hold = one - product(gh, resonance), low_in = product(g, gh);
      lanes.band_band = (hold + hold - one).v;
      lanes.band_in = (gh + gh).v;
      lanes.band_low = vaddq_f32(lanes.band_in, lanes.band_in);
      lanes.low_band = product(g, hold).v;
      lanes.low_in = low_in.v;
      lanes.low_low = (one - (low_in + low_in)).v;
      lanes.bleed = bleed.v;
      lanes.ramp = product(product(envelope, full) - F(lanes.gain), F(1.0f / float(kBlockSize))).v;
      float(*const frames)[4] = mono + grid * kFrames;
      smooth_edges(lanes, frames);
      const F largest = close_gate(lanes, frames);
      spread<count>(frames, gl, gr, left[grid], right[grid]);
      vst1q_f32(peak[grid], largest.v);
      loudest = vmaxq_f32(loudest.v, largest.v);
      fading = product(fading, fade);
    }
    for (int k = 0; k < count; ++k) {
      Voice& v = *voices[k];
      auto& e = v.wavetable_engine_;
      auto& env = v.lpg_envelope_;
      e.phase_ = p[k] * (1.0f / 128.0f);
      e.diff_out_.previous_ = lanes.prev[k];
      e.diff_out_.lp_ = lanes.diff[k];
      env.vactrol_state_ = env.gain_ = state[k];
      env.frequency_ = frequency[k];
      env.hf_bleed_ = bleed[k];
      v.decay_envelope_.value_ = fading[k];
      const auto& gains = e.post_processing_settings;
      auto finish = [&](LowPassGate& gate, float out_gain) {
        gate.previous_gain_ = out_gain * -32767.0f * state[k];
        gate.filter_frequency_ = frequency[k];
        gate.filter_.set_g_r_h(g[k], kResonance, h[k]);
        gate.filter_.band_state() = 32768.0f * lanes.band[k];
        gate.filter_.low_state() = 65536.0f * lanes.low[k];
      };
      finish(v.out_post_processor_.lpg_, gains.out_gain);
      finish(v.aux_post_processor_.lpg_, gains.aux_gain);
      if (loudest[k] <= 1.0f) continue;
      const float l = std::fabs(gl[k]), r = std::fabs(gr[k]);
      for (int grid = 0; grid < grids; ++grid) {
        peak[grid][k] = std::min(peak[grid][k], 1.0f);
        for (int i = 0; i < int(kBlockSize); ++i) {
          left[grid][k][i] = std::max(-l, std::min(l, left[grid][k][i]));
          right[grid][k][i] = std::max(-r, std::min(r, right[grid][k][i]));
        }
      }
    }
  }

  template <int count>
  void render(Voice** voices, WaveInput* params, const float* gl, const float* gr,
              float** left, float** right, float* peak) {
    bool hold = unmodulated;
    constexpr int last = count - 1;
    auto gather = [&](auto fn) { return F(fn(0), fn(1), fn(2), fn(last)); };
    for (int k = 0; k < count; ++k) {
      auto& env = voices[k]->lpg_envelope_;
      if (env.ramp_up_) {
        env.vactrol_state_ += params[k].attack;
        if (env.vactrol_state_ >= 1.0f) {
          env.vactrol_state_ = 1.0f;
          env.ramp_up_ = false;
        }
      }
    }
    F state = gather([&](int i) { return voices[i]->lpg_envelope_.vactrol_state_; });
    F level = gather([&](int i) { return voices[i]->lpg_envelope_.ramp_up_ ? state[i] : 0.0f; });
    F decay = gather([&](int i) { return params[i].decay; });
    F tail = gather([&](int i) { return params[i].tail; });
    F hf = gather([&](int i) { return params[i].colour; });
    F square = state * state, fourth = square * square;
    F falling = 1.0f - state, fall2 = falling * falling;
    F envelope = state + (decay + (1.0f - fourth) * tail) * (level - state);
    F frequency = 0.003f + 0.3f * fourth + hf * 0.04f;
    if (PLAITS_SAMPLE_RATE != 48000) frequency = frequency * kPeriodRatio;
    F bleed = (fall2 + (1.0f - fall2) * hf) * hf * hf;
    WavetableEngine* engine[4];
    WavetableEngine::Targets target[4];
    LowPassGate *main[4], *aux[4];
    float gain_delta[4], aux_delta[4];
    for (int k = 0; k < count; ++k) {
      auto& v = *voices[k];
      engine[k] = &v.wavetable_engine_;
      if (!cached) {
        auto& e = *engine[k];
        float x = e.x_pre_lp_, y = e.y_pre_lp_, z = e.z_pre_lp_;
        target[k] = e.Prepare(params[k].params);
        hold &= x == e.x_pre_lp_ && y == e.y_pre_lp_ && z == e.z_pre_lp_;
      }
      main[k] = &v.out_post_processor_.lpg_;
      aux[k] = &v.aux_post_processor_.lpg_;
      auto& env = v.lpg_envelope_;
      env.vactrol_state_ = env.gain_ = envelope[k];
      env.frequency_ = frequency[k];
      env.hf_bleed_ = bleed[k];
      main[k]->SetFilter(env.frequency());
      const auto& filter = main[k]->filter_;
      aux[k]->filter_.set_g_r_h(filter.g(), filter.r(), filter.h());
      aux[k]->filter_frequency_ = main[k]->filter_frequency_;
      const auto& gains = engine[k]->post_processing_settings;
      float gain = gains.out_gain * -32767.0f * env.gain();
      float aux_gain = gains.aux_gain * -32767.0f * env.gain();
      gain_delta[k] = (gain - main[k]->previous_gain_) / float(kBlockSize);
      aux_delta[k] = (aux_gain - aux[k]->previous_gain_) / float(kBlockSize);
      peak[k] = 0;
    }
    auto delta = [&](auto fn) { return gather([&](int i) { return fn(i) / float(kBlockSize); }); };
    F phase = gather([&](int i) { return engine[i]->phase_; });
    F freq = gather([&](int i) { return engine[i]->previous_f0_; });
    F df = 0.0f;
    F x, y, z, dx, dy, dz, lx, ly, lz, lp;
    if (!cached) {
      df = delta([&](int i) { return target[i].f - engine[i]->previous_f0_; });
      x = gather([&](int i) { return engine[i]->previous_x_; });
      y = gather([&](int i) { return engine[i]->previous_y_; });
      z = gather([&](int i) { return engine[i]->previous_z_; });
      dx = delta([&](int i) { return target[i].x - engine[i]->previous_x_; });
      dy = delta([&](int i) { return target[i].y - engine[i]->previous_y_; });
      dz = delta([&](int i) { return target[i].z - engine[i]->previous_z_; });
      lx = gather([&](int i) { return engine[i]->x_lp_; });
      ly = gather([&](int i) { return engine[i]->y_lp_; });
      lz = gather([&](int i) { return engine[i]->z_lp_; });
      lp = gather([&](int i) { return target[i].lp; });
    }
    F prev = gather([&](int i) { return engine[i]->diff_out_.previous_; });
    F diff = gather([&](int i) { return engine[i]->diff_out_.lp_; });
    auto gains = [&]() {
      return gather([&](int i) { return (1.0f / (freq[i] * 131072.0f)) * (0.95f - freq[i] * kRateRatio); });
    };
    auto cutoffs = [&]() { return gather([&](int i) { return std::min(128.0f * freq[i], 1.0f); }); };
    bool factory = true;
    for (int i = 0; i < count; ++i) factory &= engine[i]->factory_;
    bool steady = true;
    for (int i = 0; i < count; ++i) steady &= freq[i] + df[i] == freq[i];
    F wave_gain = cached ? held_gain : gains(), cutoff = cached ? held_cutoff : cutoffs();
    auto fixed = [](F a, F b) {
      auto match = vreinterpretq_u64_u32(vceqq_f32(a.v, b.v));
      return (vgetq_lane_u64(match, 0) & vgetq_lane_u64(match, 1)) == UINT64_MAX;
    };
    bool settled = cached || (fixed(x, x + dx) && fixed(y, y + dy) && fixed(z, z + dz) &&
                   fixed(lx, lx + lp * (x - lx)) && fixed(ly, ly + lp * (y - ly)) &&
                   fixed(lz, lz + lp * (z - lz)));
    const bool reuse = cached;
    if (!cached && settled && steady && hold) {
      held_gain = wave_gain;
      held_cutoff = cutoff;
      cached = true;
      blended = false;
    }
    F samples[kBlockSize];
    auto render_blended = [&] {
      if (!blended) blend_waves(count);
      const float* wave[4];
      for (int k = 0; k < 4; ++k) wave[k] = blend[shared ? 0 : std::min(k, last)];
      alignas(16) float mono[kBlockSize][4];
      phase = read_waves(wave, phase * 128.0f, freq * 128.0f, mono, kFrames) * (1.0f / 128.0f);
      for (size_t j = 0; j < kBlockSize; ++j) {
        const F mix = vld1q_f32(mono[j]);
        diff = diff + cutoff * ((mix - prev) - diff);
        prev = mix;
        samples[j] = diff * wave_gain;
      }
    };
    if (reuse && steady) {
      render_blended();
    } else {
      auto general = [&](auto factory_tag) {
        constexpr bool Factory = decltype(factory_tag)::value;
        F last_ix = 0.0f, last_iy = 0.0f, last_iz = 0.0f;
        bool have_corners = false;
        for (size_t j = 0; j < kBlockSize; ++j) {
          freq = freq + df;

          phase = phase + freq;
          phase = phase - phase.trunc();
          F p = phase * 128.0f;
          int32x4_t ii = vcvtq_s32_f32(p.v);
          F index(vcvtq_f32_s32(ii)), f = p - index;
          if (!settled || (!reuse && !j)) {
            x = x + dx;
            y = y + dy;
            z = z + dz;
            lx = lx + lp * (x - lx);
            ly = ly + lp * (y - ly);
            lz = lz + lp * (z - lz);
            F ix = lx.trunc(), iy = ly.trunc(), iz = lz.trunc();
            fx = lx - ix;
            fy = ly - iy;
            fz = lz - iz;
            bool changed = !have_corners;
            if (!changed) {
              uint32x4_t eq = vceqq_f32(ix.v, last_ix.v);
              eq = vandq_u32(eq, vceqq_f32(iy.v, last_iy.v));
              eq = vandq_u32(eq, vceqq_f32(iz.v, last_iz.v));
              uint64x2_t both = vreinterpretq_u64_u32(eq);
              changed = (vgetq_lane_u64(both, 0) & vgetq_lane_u64(both, 1)) != UINT64_MAX;
            }
            if (changed) {
              last_ix = ix;
              last_iy = iy;
              last_iz = iz;
              have_corners = true;
              same = true;
              for (int k = 0; k < count; ++k) {
                int bank = int(iz[k]);
                int a = bank < 4 ? bank : 7 - bank;
                int b = bank < 3 ? bank + 1 : std::max(0, 6 - bank);
                const int across = ix[k] < 7 ? 1 : 0;
                const int down = iy[k] < 7 ? 8 : 0;
                const auto* map = engine[k]->wave_map_ + int(ix[k]) + 8 * int(iy[k]);
                for (int plane = 0; plane < 2; ++plane) {
                  const auto* cell = map + 64 * (plane ? b : a);
                  corners[plane * 4][k] = cell[0];
                  corners[plane * 4 + 1][k] = cell[across];
                  corners[plane * 4 + 2][k] = cell[down];
                  corners[plane * 4 + 3][k] = cell[across + down];
                }
                same &= a == b;
              }
            }
          }
          F mix;
          if constexpr (count == 3) {
            const int i0 = vgetq_lane_s32(ii, 0);
            const int i1 = vgetq_lane_s32(ii, 1);
            const int i2 = vgetq_lane_s32(ii, 2);
            mix = render_plane3<Factory>(corners, 0, i0, i1, i2, fx, fy, f);
            if (!same) {
              mix = mix + (render_plane3<Factory>(corners, 4, i0, i1, i2, fx, fy, f) - mix) * fz;
            }
          } else {
            auto plane = [&](int offset) {
              auto wave = [&](int n) {
                auto ptr = [&](int k) { return corners[offset + n][k] + int(index[k]); };
                if (factory) return twill::neon::cubic<true>(vld1_s16(ptr(0)), vld1_s16(ptr(1)),
                                                             vld1_s16(ptr(2)), vld1_s16(ptr(last)), f);
                return twill::neon::cubic<false>(vld1_s16(ptr(0)), vld1_s16(ptr(1)), vld1_s16(ptr(2)),
                                                 vld1_s16(ptr(last)), f);
              };
              F a = wave(0), b = wave(1), c = wave(2), d = wave(3);
              F u = a + (b - a) * fx, v = c + (d - c) * fx;
              return u + (v - u) * fy;
            };
            mix = plane(0);
            if (!same) mix = mix + (plane(4) - mix) * fz;
          }
          if (!steady) {
            wave_gain = gains();
            cutoff = cutoffs();
          }
          diff = diff + cutoff * ((mix - prev) - diff);
          prev = mix;
          samples[j] = diff * wave_gain;
        }
      };
      if (factory) general(std::true_type{});
      else general(std::false_type{});
    }
    Filter primary{gather([&](int i) { return main[i]->filter_.band_state(); }),
                   gather([&](int i) { return main[i]->filter_.low_state(); })};
    F g = gather([&](int i) { return main[i]->filter_.g(); });
    F r = gather([&](int i) { return main[i]->filter_.r(); });
    F h = gather([&](int i) { return main[i]->filter_.h(); });
    F gain = gather([&](int i) { return main[i]->previous_gain_; });
    F dg = gather([&](int i) { return gain_delta[i]; });
    float32x4_t largest = vdupq_n_f32(0);
    float32x4_t slice[4];
    for (size_t j = 0; j < kBlockSize; ++j) {
      gain = gain + dg;
      F s = samples[j] * gain;
      F filtered = primary.run(s, g, r, h);
      F val = filtered + (s - filtered) * bleed;
      auto pcm = vqmovn_s32(vaddq_s32(vcvtq_s32_f32(val.v), vdupq_n_s32(1)));
      F mono = vcvtq_n_f32_s32(vmovl_s16(pcm), 15);
      largest = vmaxq_f32(largest, vabsq_f32(mono.v));
      slice[j % 4] = mono.v;
      if (j % 4 == 3) {
        auto ab = vtrnq_f32(slice[0], slice[1]), cd = vtrnq_f32(slice[2], slice[3]);
        auto store = [&](int i, float32x4_t m) {
          vst1q_f32(left[i] + j - 3, vmulq_n_f32(m, gl[i]));
          vst1q_f32(right[i] + j - 3, vmulq_n_f32(m, gr[i]));
        };
        store(0, vcombine_f32(vget_low_f32(ab.val[0]), vget_low_f32(cd.val[0])));
        store(1, vcombine_f32(vget_low_f32(ab.val[1]), vget_low_f32(cd.val[1])));
        store(2, vcombine_f32(vget_high_f32(ab.val[0]), vget_high_f32(cd.val[0])));
        if (count == 4) store(3, vcombine_f32(vget_high_f32(ab.val[1]), vget_high_f32(cd.val[1])));
      }
    }
    for (int k = 0; k < count; ++k) {
      peak[k] = largest[k];
      auto& e = *engine[k];
      e.phase_ = phase[k];
      e.previous_f0_ = freq[k];
      if (!reuse) {
        e.previous_x_ = x[k];
        e.previous_y_ = y[k];
        e.previous_z_ = z[k];
        e.x_lp_ = lx[k];
        e.y_lp_ = ly[k];
        e.z_lp_ = lz[k];
      }
      e.diff_out_.previous_ = prev[k];
      e.diff_out_.lp_ = diff[k];
      main[k]->previous_gain_ = gain[k];
      aux[k]->previous_gain_ += aux_delta[k] * float(kBlockSize);
      main[k]->filter_.band_state() = primary.band[k];
      main[k]->filter_.low_state() = primary.low[k];
      aux[k]->filter_.band_state() = primary.band[k];
      aux[k]->filter_.low_state() = primary.low[k];
    }
  }
};
}
