#include <cstddef>
#include <pthread.h>
#include <errno.h>
#include <cstdint>
#include <new>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

#include "engine/Sample.h"

extern "C" {
int __stack_chk_guard = 0;
void __stack_chk_fail() { for (;;) {} }
int raise(int) { return 0; }
int pthread_mutex_lock(pthread_mutex_t*) { return 0; }
int pthread_mutex_unlock(pthread_mutex_t*) { return 0; }
int pthread_mutex_init(pthread_mutex_t*, const pthread_mutexattr_t*) { return 0; }
int pthread_mutex_destroy(pthread_mutex_t*) { return 0; }
int pthread_cond_init(pthread_cond_t*, const pthread_condattr_t*) { return 0; }
int pthread_cond_destroy(pthread_cond_t*) { return 0; }
}

void* operator new(std::size_t size, std::align_val_t) {
  void* p = ::operator new(size + 64);
  std::uintptr_t a = (reinterpret_cast<std::uintptr_t>(p) + 63) & ~std::uintptr_t(63);
  return reinterpret_cast<void*>(a);
}
void* operator new(std::size_t size, const std::nothrow_t&) noexcept { return ::operator new(size); }
void operator delete(void*, std::align_val_t) noexcept {}
void operator delete(void*, std::size_t, std::align_val_t) noexcept {}
void operator delete(void*, const std::nothrow_t&) noexcept {}

namespace std {
void __throw_length_error(const char*) { for (;;) {} }
void __throw_bad_array_new_length() { for (;;) {} }
void __throw_bad_alloc() { for (;;) {} }
void __throw_bad_function_call() { for (;;) {} }
void __throw_system_error(int) { for (;;) {} }
void terminate() { for (;;) {} }
thread::_State::~_State() {}
void thread::_M_start_thread(unique_ptr<_State, default_delete<_State>>, void (*)()) {}
void thread::join() {}
condition_variable::condition_variable() noexcept {}
condition_variable::~condition_variable() noexcept {}
void condition_variable::notify_all() noexcept {}
void condition_variable::wait(unique_lock<mutex>&) {}
namespace chrono {
steady_clock::time_point steady_clock::now() noexcept { return time_point(duration(0)); }
}
}

namespace twill {
std::vector<int> transient_slices(const SampleData&, float, float, int) { return {}; }
}

extern "C" {
int* __errno_location(void) { return &errno; }
int __nanosleep64(const void*, void*) { return 0; }
}
