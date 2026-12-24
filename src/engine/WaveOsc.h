#pragma once
#include <cmath>

#include "model/Project.h"

namespace twill {

constexpr float kHighestWaveStep = 0.49f;

inline float wave_step(float note, float sample_rate) {
  return std::fmin(kHighestWaveStep, 440.0f * std::exp2((note - 69) / 12) / sample_rate);
}

inline float smooth_wave_edge(float phase, float step) {
  if (phase < step) {
    const float t = phase / step;
    return t + t - t * t - 1;
  }
  if (phase > 1 - step) {
    const float t = (phase - 1) / step;
    return t * t + t + t + 1;
  }
  return 0;
}

inline float sine_wave(float phase) {
  const float t = 2 * phase - 1;
  const float arc = -4 * t * (1 - std::fabs(t));
  return arc * (0.775f + 0.225f * std::fabs(arc));
}

inline float triangle_wave(float phase) { return 1 - 4 * std::fabs(phase - 0.5f); }

inline float saw_wave(float phase, float step) { return 2 * phase - 1 - smooth_wave_edge(phase, step); }

inline float square_wave(float phase, float step) {
  const bool high = phase < 0.5f;
  return (high ? 1.0f : -1.0f) + smooth_wave_edge(phase, step) - smooth_wave_edge(high ? phase + 0.5f : phase - 0.5f, step);
}

inline void render_wave(WaveShape shape, float& phase, float step, float* out, int frames) {
  constexpr float kLevel = 0.5f;
  auto run = [&](auto wave) {
    float at = phase;
    for (int i = 0; i < frames; ++i) {
      out[i] = kLevel * wave(at);
      at += step;
      if (at >= 1) at -= 1;
    }
    phase = at;
  };
  switch (shape) {
    case WaveShape::Sine: return run(sine_wave);
    case WaveShape::Triangle: return run(triangle_wave);
    case WaveShape::Saw: return run([step](float at) { return saw_wave(at, step); });
    case WaveShape::Square: return run([step](float at) { return square_wave(at, step); });
  }
}

}
