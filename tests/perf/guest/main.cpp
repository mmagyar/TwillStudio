#include <cstdint>

#include "../params.h"
#include "engine/SamplerRun.h"

extern "C" const uint8_t perf_pcm_start[];
extern "C" const uint8_t perf_pcm_end[];
extern "C" void semihost_write0(const char* text);

namespace {

using namespace twill::perf_case;

int16_t g_pcm[4096];
float g_left[kAudioFrames];
float g_right[kAudioFrames];

__attribute__((noinline, section(".perf_kernel"))) void kernel_region() {
  double position = kAudioPos;
  twill::render_sample_run(g_pcm, kAudioChannels, position, kAudioInc, g_left, g_right, kAudioFrames);
}

uint64_t digest_bytes(uint64_t hash, const void* data, size_t size) {
  const auto* bytes = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < size; ++i) {
    hash ^= bytes[i];
    hash *= 1099511628211ull;
  }
  return hash;
}

}  // namespace

extern "C" int guest_main() {
  const size_t size = size_t(perf_pcm_end - perf_pcm_start);
  if (size > sizeof g_pcm) {
    semihost_write0("guest_error=pcm_too_large\n");
    return 1;
  }
  auto* pcm = reinterpret_cast<uint8_t*>(g_pcm);
  for (size_t i = 0; i < size; ++i) pcm[i] = perf_pcm_start[i];

  kernel_region();

  uint64_t digest = 1469598103934665603ull;
  digest = digest_bytes(digest, g_left, sizeof g_left);
  digest = digest_bytes(digest, g_right, sizeof g_right);

  char text[32] = "guest_digest=";
  const char* hex = "0123456789abcdef";
  for (int i = 0; i < 16; ++i) text[13 + i] = hex[(digest >> (60 - 4 * i)) & 0xf];
  text[29] = '\n';
  text[30] = 0;
  semihost_write0(text);
  return 0;
}
