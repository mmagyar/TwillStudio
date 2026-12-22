#pragma once
#include <cstdint>

namespace twill::perf_case {

inline constexpr int kSamplerMixFrames = 48000;
inline constexpr int kSamplerMixBlock = 12;
inline constexpr int kSamplerMixCallback = 1024;
inline constexpr int kSamplerMixLayers = 4;
inline constexpr int kSamplerMixGrids = kSamplerMixFrames / kSamplerMixBlock;
inline constexpr int kSamplerMixPcmFrames = 6144;

struct SamplerMixLayer {
  double position, increment;
  int32_t begin, end, loop_start, loop_end;
  int32_t loop, crossfade, linear_crossfade, reserved;
};
static_assert(sizeof(SamplerMixLayer) == 48);

struct SamplerMixTape {
  SamplerMixLayer layers[2][kSamplerMixLayers];
  float gains[kSamplerMixLayers][kSamplerMixGrids][2];
  int16_t mono[kSamplerMixPcmFrames];
  int16_t stereo[2 * kSamplerMixPcmFrames];
};
static_assert(sizeof(SamplerMixTape) == 165248);

}  // namespace twill::perf_case
