#include <algorithm>
#include <arm_neon.h>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "../SamplerMixTape.h"
#include "engine/Engine.h"
#include "engine/Sample.h"
#ifdef TWILL_VITA_NEON
#include "engine/Neon.h"
#endif

extern "C" {
void semihost_write0(const char* text);
int __stack_chk_guard = 0;
__attribute__((section(".perf_support"))) void __stack_chk_fail() { for (;;) {} }
__attribute__((section(".perf_support"))) int raise(int) { return 0; }

__attribute__((section(".perf_mix"), optimize("no-tree-loop-distribute-patterns"))) void* memset(
    void* destination, int value, size_t size) {
  auto* bytes = static_cast<uint8_t*>(destination);
  const auto block = vdupq_n_u8(uint8_t(value));
  for (; size >= 16; size -= 16, bytes += 16) vst1q_u8(bytes, block);
  while (size--) *bytes++ = uint8_t(value);
  return destination;
}

__attribute__((section(".perf_mix"), optimize("no-tree-loop-distribute-patterns"))) void* memcpy(
    void* destination, const void* source, size_t size) {
  auto* to = static_cast<uint8_t*>(destination);
  const auto* from = static_cast<const uint8_t*>(source);
  for (; size >= 16; size -= 16, to += 16, from += 16) vst1q_u8(to, vld1q_u8(from));
  for (; size >= 4; size -= 4, to += 4, from += 4)
    vst1_lane_u32(reinterpret_cast<uint32_t*>(to), vld1_dup_u32(reinterpret_cast<const uint32_t*>(from)), 0);
  while (size--) *to++ = *from++;
  return destination;
}

__attribute__((optimize("no-tree-loop-distribute-patterns"))) void* memmove(void* destination, const void* source,
                                                                             size_t size) {
  auto* to = static_cast<uint8_t*>(destination);
  const auto* from = static_cast<const uint8_t*>(source);
  if (to < from)
    while (size--) *to++ = *from++;
  else
    while (size--) to[size] = from[size];
  return destination;
}

__thread int guest_errno asm("errno");
void* __aeabi_read_tp() {
  static unsigned char storage[1024];
  return storage;
}
__attribute__((noinline)) void sampler_measured() { asm volatile("" ::: "memory"); }
}

namespace {

using namespace twill::perf_case;
using twill::Engine;
using twill::LoopMode;
using twill::SampleData;

constexpr int kEdgeFrames = 64;
constexpr int kBlock = kSamplerMixBlock;

__attribute__((section(".guarded.mono"), aligned(16))) int16_t g_edge_mono[kEdgeFrames];
__attribute__((section(".guarded.stereo"), aligned(16))) int16_t g_edge_stereo[2 * kEdgeFrames];
alignas(16) unsigned char g_heap[65536];
size_t g_heap_used = 0;

}  // namespace

void* operator new(std::size_t size) {
  if (size == sizeof g_edge_mono) return g_edge_mono;
  if (size == sizeof g_edge_stereo) return g_edge_stereo;
  void* block = g_heap + g_heap_used;
  g_heap_used = (g_heap_used + size + 15) & ~size_t(15);
  return block;
}
void operator delete(void*) noexcept {}
void operator delete(void*, std::size_t) noexcept {}
namespace std {
void __throw_length_error(const char*) { for (;;) {} }
}

namespace {

extern "C" const SamplerMixTape perf_sampler_mix_start[];
extern "C" const unsigned char perf_sampler_mix_end[];

struct VoiceBlock {
  float l[kBlock], r[kBlock];
  float send_c = 0, send_d = 0, send_r = 0;
  bool sends = false;
  int tl = 0;
  float meter = 0;
};

alignas(64) unsigned char g_engine[sizeof(Engine)];
alignas(16) unsigned char g_voices[kSamplerMixLayers][sizeof(Engine::Voice)];
uint64_t g_hash = 1469598103934665603ull;
uint32_t g_random = 20260107;

Engine& engine() { return *reinterpret_cast<Engine*>(g_engine); }
Engine::Voice& voice(int index) { return *reinterpret_cast<Engine::Voice*>(g_voices[index]); }

void digest(const void* data, size_t size) {
  const auto* bytes = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < size; ++i) g_hash = (g_hash ^ bytes[i]) * 1099511628211ull;
}

template <typename T>
void digest_value(T value) {
  digest(&value, sizeof value);
}

void digest_voice(const Engine::Voice& v) {
  digest_value(v.pos);
  digest_value(int32_t(v.dir));
  digest_value(int32_t(v.done));
}

float random_unit() {
  g_random = g_random * 1664525u + 1013904223u;
  return float(int32_t(g_random) >> 8) * (1.0f / 8388608.0f);
}

void start(Engine::Voice& v, const SampleData& sample, const SamplerMixLayer& layer) {
  v.done = false;
  v.sample = &sample;
  v.pos = layer.position;
  v.inc = layer.increment;
  v.dir = 1;
  v.begin = layer.begin;
  v.end = layer.end;
  v.loop_a = layer.loop_start;
  v.loop_b = layer.loop_end;
  v.loop = LoopMode(layer.loop);
  v.xfade = layer.crossfade;
  v.xfade_linear = layer.linear_crossfade != 0;
}

#ifdef TWILL_VITA_NEON
__attribute__((noinline, section(".perf_mix"))) void mix_block(const float* const (&l)[kSamplerMixLayers],
                                                               const float* const (&r)[kSamplerMixLayers],
                                                               const float (&gains)[kSamplerMixLayers][2],
                                                               VoiceBlock* voices, float* peaks, float* meters,
                                                               float* out, int n) {
  for (int k = 0; k < kSamplerMixLayers; ++k) {
    voices[k].tl = k;
    voices[k].meter =
        twill::neon::pan<false>(l[k], r[k], gains[k][0], gains[k][1], voices[k].l, voices[k].r, n, peaks[k]);
  }
  twill::neon::Mixer<kBlock> sum;
  for (int k = 0; k < kSamplerMixLayers; ++k) {
    const VoiceBlock& block = voices[k];
    if (block.tl < 0) continue;
    if (n == kBlock) sum.add_dry(block);
    else sum.add(block, n, nullptr, nullptr, nullptr);
    meters[block.tl] = std::max(meters[block.tl], block.meter);
  }
  sum.write(out, n);
}

float pan(const float* l, const float* r, float gl, float gr, float* left, float* right, int n, float& peak) {
  return twill::neon::pan<false>(l, r, gl, gr, left, right, n, peak);
}

void mix_sends(const VoiceBlock* voices, int count, float* out, float (&buses)[3][2 * kBlock], int n) {
  twill::neon::Mixer<kBlock> sum;
  for (int k = 0; k < count; ++k) sum.add(voices[k], n, buses[0], buses[1], buses[2]);
  sum.write(out, n);
}
#else
float pan(const float* l, const float* r, float gl, float gr, float* left, float* right, int n, float& peak) {
  float meter = 0;
  for (int i = 0; i < n; ++i) {
    left[i] = l[i] * gl;
    right[i] = r[i] * gr;
    peak = std::max(peak, std::max(std::fabs(l[i]), std::fabs(r[i])));
    meter = std::max(meter, std::max(std::fabs(left[i]), std::fabs(right[i])));
  }
  return meter;
}

void mix_sends(const VoiceBlock* voices, int count, float* out, float (&buses)[3][2 * kBlock], int n) {
  std::fill_n(out, 2 * n, 0.0f);
  for (int k = 0; k < count; ++k) {
    const float sends[3] = {voices[k].send_c, voices[k].send_d, voices[k].send_r};
    for (int i = 0; i < 2 * n; ++i) {
      const float value = i % 2 ? voices[k].r[i / 2] : voices[k].l[i / 2];
      out[i] += value;
      for (int bus = 0; voices[k].sends && bus < 3; ++bus) buses[bus][i] += value * sends[bus];
    }
  }
}

void mix_block(const float* const (&l)[kSamplerMixLayers], const float* const (&r)[kSamplerMixLayers],
               const float (&gains)[kSamplerMixLayers][2], VoiceBlock* voices, float* peaks, float* meters,
               float* out, int n) {
  float unused[3][2 * kBlock]{};
  for (int k = 0; k < kSamplerMixLayers; ++k)
    meters[k] =
        std::max(meters[k], pan(l[k], r[k], gains[k][0], gains[k][1], voices[k].l, voices[k].r, n, peaks[k]));
  mix_sends(voices, kSamplerMixLayers, out, unused, n);
}
#endif

#if SAMPLER_MIX_CASE < 2

float g_layers[kSamplerMixLayers][2][kSamplerMixFrames];
float g_output[2 * kSamplerMixFrames];

int block_size(int frame) {
  const int grid = kBlock - frame % kBlock;
  const int callback = kSamplerMixCallback - frame % kSamplerMixCallback;
  return std::min(std::min(grid, callback), kSamplerMixFrames - frame);
}

void run() {
  constexpr int source = SAMPLER_MIX_CASE;
  const SamplerMixTape& tape = perf_sampler_mix_start[0];
  SampleData sample;
  sample.frames = kSamplerMixPcmFrames;
  sample.channels = source + 1;
  const int16_t* pcm = source ? tape.stereo : tape.mono;
  sample.pcm.reserve(size_t(kSamplerMixPcmFrames * sample.channels));
  for (int i = 0; i < kSamplerMixPcmFrames * sample.channels; ++i) sample.pcm.push_back(pcm[i]);
  for (int k = 0; k < kSamplerMixLayers; ++k) start(voice(k), sample, tape.layers[source][k]);
  for (int frame = 0; frame < kSamplerMixFrames; frame += block_size(frame))
    for (int k = 0; k < kSamplerMixLayers; ++k)
      engine().render_sampler(voice(k), g_layers[k][0] + frame, g_layers[k][1] + frame, block_size(frame));

  VoiceBlock voices[kSamplerMixLayers];
  float peaks[kSamplerMixLayers]{}, meters[kSamplerMixLayers]{};
  for (int frame = 0; frame < kSamplerMixFrames; frame += block_size(frame)) {
    const float *l[kSamplerMixLayers], *r[kSamplerMixLayers];
    float gains[kSamplerMixLayers][2];
    for (int k = 0; k < kSamplerMixLayers; ++k) {
      l[k] = g_layers[k][0] + frame;
      r[k] = g_layers[k][1] + frame;
      gains[k][0] = tape.gains[k][frame / kBlock][0];
      gains[k][1] = tape.gains[k][frame / kBlock][1];
    }
    mix_block(l, r, gains, voices, peaks, meters, g_output + 2 * frame, block_size(frame));
  }
  sampler_measured();
  digest(g_layers, sizeof g_layers);
  digest(g_output, sizeof g_output);
  digest(peaks, sizeof peaks);
  digest(meters, sizeof meters);
  for (int k = 0; k < kSamplerMixLayers; ++k) digest_voice(voice(k));
}

#else

void fill_edge_sample(SampleData& sample, int channels) {
  sample.frames = kEdgeFrames;
  sample.channels = channels;
  sample.pcm.resize(size_t(kEdgeFrames * channels));
  for (int i = 0; i < kEdgeFrames * channels; ++i) sample.pcm[size_t(i)] = int16_t(random_unit() * 32767.0f);
}

void render_and_digest(Engine::Voice& v, int n) {
  float l[kBlock + 1], r[kBlock + 1];
  l[n] = r[n] = 0.25f;
  engine().render_sampler(v, l, r, n);
  digest(l, sizeof(float) * size_t(n + 1));
  digest(r, sizeof(float) * size_t(n + 1));
  digest_voice(v);
}

void check_edges(const SampleData& sample) {
  struct Shape {
    LoopMode loop;
    int crossfade, linear;
  };
  const Shape shapes[] = {{LoopMode::Off, 0, 0},
                          {LoopMode::Forward, 0, 0},
                          {LoopMode::Forward, 8, 1},
                          {LoopMode::Forward, 8, 0},
                          {LoopMode::PingPong, 0, 0}};
  for (const Shape& shape : shapes)
    for (const int edge : {kEdgeFrames - 9, kEdgeFrames})
      for (const double increment : {1.0, 0.8125, 1.4983070768766815, 0.1283})
        for (const int vector_frames : {3, 4, 5})
          for (const int n : {3, 4, 5, kBlock}) {
            const double limit = std::min(edge - shape.crossfade, kEdgeFrames - 3);
            const SamplerMixLayer layer = {limit - (vector_frames + 1.25) * increment, increment, 0, edge, 10, edge,
                                           int32_t(shape.loop), shape.crossfade, shape.linear, 0};
            start(voice(0), sample, layer);
            for (int block = 0; block < 6; ++block) render_and_digest(voice(0), n);
          }
}

void check_positions(const SampleData& sample) {
  for (int i = 0; i < 4096; ++i) {
    const double position = 21.0 + 20.0 * double(random_unit()) + double(random_unit()) * 0x1p-26;
    const double increment = 0.8 + 0.7 * double(random_unit()) + double(random_unit()) * 0x1p-26;
    const SamplerMixLayer layer = {position, increment, 0, kEdgeFrames, 0, kEdgeFrames, 0, 0, 0, 0};
    start(voice(0), sample, layer);
    render_and_digest(voice(0), 1 + i % kBlock);
  }
}

void check_mix() {
  for (int i = 0; i < 1536; ++i) {
    const int n = 1 + i % kBlock;
    VoiceBlock voices[3];
    float out[2 * kBlock + 1], buses[3][2 * kBlock];
    for (float& value : out) value = 0.5f;
    for (auto& bus : buses)
      for (float& value : bus) value = random_unit();
    for (int k = 0; k < 3; ++k) {
      float l[kBlock], r[kBlock], peak = 0.25f * float(k);
      for (int j = 0; j < kBlock; ++j) {
        l[j] = j % 5 == 4 ? 0.0f : random_unit();
        r[j] = j % 7 == 6 ? 0.0f : random_unit();
      }
      const float gl = k == 1 ? 0.0f : random_unit(), gr = random_unit();
      voices[k].meter = pan(l, r, gl, gr, voices[k].l, voices[k].r, n, peak);
      voices[k].sends = (i + k) % 3 != 0;
      voices[k].send_c = std::fabs(random_unit());
      voices[k].send_d = k == 2 ? 0.0f : std::fabs(random_unit());
      voices[k].send_r = std::fabs(random_unit());
      digest_value(peak);
      digest_value(voices[k].meter);
      digest(voices[k].l, sizeof(float) * size_t(n));
      digest(voices[k].r, sizeof(float) * size_t(n));
    }
    mix_sends(voices, 3, out, buses, n);
    digest(out, sizeof out);
    digest(buses, sizeof buses);
  }
}

void run() {
  for (const int channels : {1, 2}) {
    SampleData sample;
    fill_edge_sample(sample, channels);
#if SAMPLER_MIX_CASE == 3
    sample.frames += 1;
#endif
    check_edges(sample);
    check_positions(sample);
  }
  check_mix();
  sampler_measured();
}

#endif

}  // namespace

extern "C" int guest_main() {
  if (size_t(perf_sampler_mix_end - reinterpret_cast<const unsigned char*>(perf_sampler_mix_start)) !=
      sizeof(SamplerMixTape)) {
    semihost_write0("sampler_mix_error=tape_size\n");
    return 1;
  }
  run();
  char text[32] = "guest_digest=";
  for (int i = 0; i < 16; ++i) text[13 + i] = "0123456789abcdef"[(g_hash >> (60 - 4 * i)) & 15];
  text[29] = '\n';
  text[30] = 0;
  semihost_write0(text);
  return 0;
}
