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
  bool uniform = true;
};
}

namespace plaits {
using WaveFour = twill::neon::Four;

template <int count, bool Same>
__attribute__((noinline)) static void render_uniform_waves(
    const int16_t* const bases[8], WaveFour& phase, const WaveFour& freq,
    const WaveFour& fx, const WaveFour& fy, const WaveFour& fz, WaveFour* mix_out) {
  WaveFour ph = phase;
  constexpr int last = count - 1;
  for (size_t j = 0; j < kBlockSize; ++j) {
    ph = ph + freq;
    ph = ph - ph.trunc();
    WaveFour p = ph * 128.0f;
    int32x4_t ii = vcvtq_s32_f32(p.v);
    WaveFour f = p - WaveFour(vcvtq_f32_s32(ii));
    const int idx0 = vgetq_lane_s32(ii, 0);
    const int idx1 = vgetq_lane_s32(ii, 1);
    const int idx2 = vgetq_lane_s32(ii, count > 2 ? 2 : last);
    auto load_wave = [&](const int16_t* base) {
      int16x4_t a = vld1_s16(base + idx0);
      int16x4_t b = vld1_s16(base + idx1);
      int16x4_t c = vld1_s16(base + idx2);
      if constexpr (count > 3) {
        int16x4_t d = vld1_s16(base + vgetq_lane_s32(ii, 3));
        return twill::neon::cubic<false, true>(a, b, c, d, f);
      } else {
        return twill::neon::cubic3(a, b, c, f);
      }
    };
    auto plane = [&](int offset) {
      WaveFour u = load_wave(bases[offset + 0]);
      u = u + (load_wave(bases[offset + 1]) - u) * fx;
      WaveFour v = load_wave(bases[offset + 2]);
      v = v + (load_wave(bases[offset + 3]) - v) * fx;
      return u + (v - u) * fy;
    };
    WaveFour mix = plane(0);
    if constexpr (!Same) mix = mix + (plane(4) - mix) * fz;
    mix_out[j] = mix;
  }
  phase = ph;
}

template <bool Factory>
__attribute__((always_inline)) static inline WaveFour render_corner3(
    const int16_t* const (&corners)[8][4], int corner, int i0, int i1, int i2,
    const WaveFour& f) {
  int16x4_t a = vld1_s16(corners[corner][0] + i0);
  int16x4_t b = vld1_s16(corners[corner][1] + i1);
  int16x4_t c = vld1_s16(corners[corner][2] + i2);
  return twill::neon::cubic<false, Factory>(a, b, c, c, f);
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
      main[k]->filter_.set_f_q<stmlib::FREQUENCY_DIRTY>(env.frequency(), 0.4f);
      const auto& filter = main[k]->filter_;
      aux[k]->filter_.set_g_r_h(filter.g(), filter.r(), filter.h());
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
    }
    F samples[kBlockSize];
    if (!cached) {
      uniform = true;
      for (int c = 0; c < 8; ++c)
        for (int k = 1; k < count; ++k) uniform &= corners[c][k] == corners[c][0];
    }
    auto render_cached = [&](auto same_tag) {
      constexpr bool Same = decltype(same_tag)::value;
      if (uniform) {
        const int16_t* bases[8];
        for (int c = 0; c < 8; ++c) bases[c] = corners[c][0];
        render_uniform_waves<count, Same>(bases, phase, freq, fx, fy, fz, samples);
        for (size_t j = 0; j < kBlockSize; ++j) {
          F mix = samples[j];
          diff = diff + cutoff * ((mix - prev) - diff);
          prev = mix;
          samples[j] = diff * wave_gain;
        }
      } else {
        for (size_t j = 0; j < kBlockSize; ++j) {
          phase = phase + freq;
          phase = phase - phase.trunc();
          F p = phase * 128.0f, index = p.trunc(), f = p - index;
          auto wave = [&](int offset, int n) {
            auto ptr = [&](int k) { return corners[offset + n][k] + int(index[k]); };
            return twill::neon::cubic<false, true>(vld1_s16(ptr(0)), vld1_s16(ptr(1)),
                                                   vld1_s16(ptr(2)), vld1_s16(ptr(last)), f);
          };
          auto plane = [&](int offset) {
            F a = wave(offset, 0), b = wave(offset, 1), c = wave(offset, 2), d = wave(offset, 3);
            F u = a + (b - a) * fx, v = c + (d - c) * fx;
            return u + (v - u) * fy;
          };
          F mix = plane(0);
          if constexpr (!Same) mix = mix + (plane(4) - mix) * fz;
          diff = diff + cutoff * ((mix - prev) - diff);
          prev = mix;
          samples[j] = diff * wave_gain;
        }
      }
    };
    if (reuse && steady && factory) {
      if (same) render_cached(std::integral_constant<bool, true>{});
      else render_cached(std::integral_constant<bool, false>{});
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
                if (factory) return twill::neon::cubic<false, true>(vld1_s16(ptr(0)), vld1_s16(ptr(1)),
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
    auto filter = [&](LowPassGate** gates) {
      return Filter{gather([&](int i) { return gates[i]->filter_.band_state(); }),
                    gather([&](int i) { return gates[i]->filter_.low_state(); })};
    };
    Filter primary = filter(main), other = filter(aux);
    F g = gather([&](int i) { return main[i]->filter_.g(); });
    F r = gather([&](int i) { return main[i]->filter_.r(); });
    F h = gather([&](int i) { return main[i]->filter_.h(); });
    F gain = gather([&](int i) { return main[i]->previous_gain_; });
    F alt = gather([&](int i) { return aux[i]->previous_gain_; });
    F dg = gather([&](int i) { return gain_delta[i]; });
    F da = gather([&](int i) { return aux_delta[i]; });
    float32x4_t largest = vdupq_n_f32(0);
    float32x4_t slice[4];
    for (size_t j = 0; j < kBlockSize; ++j) {
      gain = gain + dg;
      alt = alt + da;
      F s = samples[j] * gain;
      F filtered = primary.run(s, g, r, h);
      other.run((samples[j] * 32.0f).trunc() * (1.0f / 32.0f) * alt, g, r, h);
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
      aux[k]->previous_gain_ = alt[k];
      main[k]->filter_.band_state() = primary.band[k];
      main[k]->filter_.low_state() = primary.low[k];
      aux[k]->filter_.band_state() = other.band[k];
      aux[k]->filter_.low_state() = other.low[k];
    }
  }
};
}
