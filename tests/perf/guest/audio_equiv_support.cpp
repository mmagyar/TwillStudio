#include <cstddef>

extern "C" {
__thread int errno;
static unsigned char tls[1024];
void* __aeabi_read_tp(void) { return tls; }
float sqrtf(float x) {
  float result;
  __asm__("vsqrt.f32 %0, %1" : "=w"(result) : "w"(x));
  return result;
}
float __sqrtf(float x) __attribute__((alias("sqrtf")));
}

alignas(16) static unsigned char g_arena[32 * 1024 * 1024];
static std::size_t g_arena_used = 0;

void* operator new(std::size_t size) {
  void* p = g_arena + g_arena_used;
  g_arena_used = (g_arena_used + size + 15) & ~std::size_t(15);
  return p;
}

void* operator new[](std::size_t size) { return ::operator new(size); }

void operator delete(void*) noexcept {}
void operator delete(void*, std::size_t) noexcept {}
void operator delete[](void*) noexcept {}
void operator delete[](void*, std::size_t) noexcept {}
