#include <cstddef>
#include <pthread.h>
#include <errno.h>
#include <cstdint>
#include <new>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include "engine/Effects.h"

extern "C" {
int __stack_chk_guard = 0;
void __stack_chk_fail() { for (;;) {} }
int raise(int) { return 0; }
int pthread_mutex_lock(pthread_mutex_t*) { return 0; }
int pthread_mutex_unlock(pthread_mutex_t*) { return 0; }
}

void* operator new(std::size_t size, std::align_val_t) {
  void* p = ::operator new(size + 64);
  std::uintptr_t a = (reinterpret_cast<std::uintptr_t>(p) + 63) & ~std::uintptr_t(63);
  return reinterpret_cast<void*>(a);
}
void operator delete(void*, std::align_val_t) noexcept {}
void operator delete(void*, std::size_t, std::align_val_t) noexcept {}

namespace std {
void __throw_length_error(const char*) { for (;;) {} }
void __throw_bad_array_new_length() { for (;;) {} }
void __throw_system_error(int) { for (;;) {} }
thread::_State::~_State() {}
void thread::_M_start_thread(unique_ptr<_State, default_delete<_State>>, void (*)()) {}
condition_variable::condition_variable() noexcept {}
condition_variable::~condition_variable() noexcept {}
void condition_variable::notify_all() noexcept {}
void condition_variable::wait(unique_lock<mutex>&) {}
namespace chrono {
steady_clock::time_point steady_clock::now() noexcept { return time_point(duration(0)); }
}
}

namespace twill {
Effects::Effects(int) : rate_{} {}
Effects::~Effects() {}
void Effects::ReverbsDeleter::operator()(Reverbs*) const {}
void Effects::process(const MixSettings&, float, const float*, const float*, const float*, float*, int, float) {}
bool Effects::add_chorus(const MixSettings&, const float*, float*, int) { return false; }
bool Effects::add_delay(const MixSettings&, float, const float*, float*, int, float) { return false; }
bool Effects::add_reverb(const MixSettings&, const float*, float*, int) { return false; }
int Effects::sounding(const float*, const float*, const float*, int) const { return 0; }
void Effects::add_returns(const float*, const float*, const float*, float*, int) {}
void Effects::master_eq(const MixSettings&, float*, int) {}
bool Effects::advance_dry(const MixSettings&, float, float, int, int) { return false; }
void Effects::master_compressor(const MixSettings&, float*, int) {}
void Effects::master_out(const MixSettings&, float*, int, float) {}
}
extern "C" {
int* __errno_location(void) { return &errno; }
int __nanosleep64(const void*, void*) { return 0; }
}
