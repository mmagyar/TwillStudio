#if defined(TWILL_PERF_COUNTERS) && !defined(TWILL_PERF_GUEST) && defined(__linux__)
#include "perf/RealtimeAudit.h"

#include <cstdarg>
#include <cstddef>
#include <cstdlib>
#include <cstdio>
#include <ctime>
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <sys/types.h>
#include <unistd.h>

using twill::perf::AuditOp;
using twill::perf::AuditRole;
using twill::perf::AuditSite;

extern "C" {
void* __real_malloc(size_t);
void __real_free(void*);
}

namespace twill::perf {
void* raw_heap_allocate(size_t size, size_t alignment) {
  if (size == 0) size = 1;
  if (alignment <= alignof(std::max_align_t)) return __real_malloc(size);
  void* pointer = nullptr;
  if (::posix_memalign(&pointer, alignment, size) != 0) return nullptr;
  return pointer;
}

void raw_heap_free(void* pointer) noexcept { __real_free(pointer); }
}

extern "C" {
void* __real_malloc(size_t);
void* __wrap_malloc(size_t size) {
  void* pointer = __real_malloc(size);
  if (pointer) twill::perf::record(AuditOp::Allocation, AuditSite::Heap);
  return pointer;
}

void* __real_calloc(size_t, size_t);
void* __wrap_calloc(size_t count, size_t size) {
  void* pointer = __real_calloc(count, size);
  if (pointer) twill::perf::record(AuditOp::Allocation, AuditSite::Heap);
  return pointer;
}

void* __real_realloc(void*, size_t);
void* __wrap_realloc(void* pointer, size_t size) {
  void* result = __real_realloc(pointer, size);
  if (pointer && (result || size == 0)) twill::perf::record(AuditOp::Free, AuditSite::Heap);
  if (result) twill::perf::record(AuditOp::Allocation, AuditSite::Heap);
  return result;
}

void __real_free(void*);
void __wrap_free(void* pointer) {
  if (pointer) twill::perf::record(AuditOp::Free, AuditSite::Heap);
  __real_free(pointer);
}

void __real__ZNSt18condition_variable4waitERSt11unique_lockISt5mutexE(void*, void*);
void __wrap__ZNSt18condition_variable4waitERSt11unique_lockISt5mutexE(void* self, void* lock) {
  twill::perf::record(AuditOp::BlockingWait, AuditSite::CondWait);
  __real__ZNSt18condition_variable4waitERSt11unique_lockISt5mutexE(self, lock);
}

int __real_pthread_mutex_lock(pthread_mutex_t*);
int __wrap_pthread_mutex_lock(pthread_mutex_t* mutex) {
  twill::perf::record(AuditOp::BlockingLock, AuditSite::MutexLock);
  return __real_pthread_mutex_lock(mutex);
}

int __real_pthread_cond_wait(pthread_cond_t*, pthread_mutex_t*);
int __wrap_pthread_cond_wait(pthread_cond_t* cond, pthread_mutex_t* mutex) {
  twill::perf::record(AuditOp::BlockingWait, AuditSite::CondWait);
  return __real_pthread_cond_wait(cond, mutex);
}

int __real_pthread_cond_timedwait(pthread_cond_t*, pthread_mutex_t*, const struct timespec*);
int __wrap_pthread_cond_timedwait(pthread_cond_t* cond, pthread_mutex_t* mutex, const struct timespec* abs) {
  twill::perf::record(AuditOp::BlockingWait, AuditSite::CondWait);
  return __real_pthread_cond_timedwait(cond, mutex, abs);
}

int __real_nanosleep(const struct timespec*, struct timespec*);
int __wrap_nanosleep(const struct timespec* req, struct timespec* rem) {
  twill::perf::record(AuditOp::BlockingWait, AuditSite::SleepWait);
  return __real_nanosleep(req, rem);
}

unsigned int __real_sleep(unsigned int);
unsigned int __wrap_sleep(unsigned int seconds) {
  twill::perf::record(AuditOp::BlockingWait, AuditSite::SleepWait);
  return __real_sleep(seconds);
}

int __real_usleep(useconds_t);
int __wrap_usleep(useconds_t usec) {
  twill::perf::record(AuditOp::BlockingWait, AuditSite::SleepWait);
  return __real_usleep(usec);
}

int __real_sem_wait(sem_t*);
int __wrap_sem_wait(sem_t* sem) {
  const AuditRole role = twill::perf::current_role();
  const AuditSite site = role == AuditRole::SafeProducer ? AuditSite::SafeProducerSpaceWait : AuditSite::SemaphoreWait;
  twill::perf::record(AuditOp::BlockingWait, site);
  return __real_sem_wait(sem);
}

ssize_t __real_read(int, void*, size_t);
ssize_t __wrap_read(int fd, void* buffer, size_t size) {
  twill::perf::record(AuditOp::Io, AuditSite::LibcIo);
  return __real_read(fd, buffer, size);
}

ssize_t __real_write(int, const void*, size_t);
ssize_t __wrap_write(int fd, const void* buffer, size_t size) {
  twill::perf::record(AuditOp::Io, AuditSite::LibcIo);
  return __real_write(fd, buffer, size);
}

int __real_open(const char*, int, ...);
int __wrap_open(const char* path, int flags, ...) {
  twill::perf::record(AuditOp::Io, AuditSite::LibcIo);
  mode_t mode = 0;
  if (flags & O_CREAT) {
    va_list args;
    va_start(args, flags);
    mode = mode_t(va_arg(args, int));
    va_end(args);
  }
  return __real_open(path, flags, mode);
}

int __real_close(int);
int __wrap_close(int fd) {
  twill::perf::record(AuditOp::Io, AuditSite::LibcIo);
  return __real_close(fd);
}

FILE* __real_fopen(const char*, const char*);
FILE* __wrap_fopen(const char* path, const char* mode) {
  twill::perf::record(AuditOp::Io, AuditSite::LibcIo);
  return __real_fopen(path, mode);
}

size_t __real_fread(void*, size_t, size_t, FILE*);
size_t __wrap_fread(void* data, size_t size, size_t count, FILE* file) {
  twill::perf::record(AuditOp::Io, AuditSite::LibcIo);
  return __real_fread(data, size, count, file);
}

size_t __real_fwrite(const void*, size_t, size_t, FILE*);
size_t __wrap_fwrite(const void* data, size_t size, size_t count, FILE* file) {
  twill::perf::record(AuditOp::Io, AuditSite::LibcIo);
  return __real_fwrite(data, size, count, file);
}

int __real_fclose(FILE*);
int __wrap_fclose(FILE* file) {
  twill::perf::record(AuditOp::Io, AuditSite::LibcIo);
  return __real_fclose(file);
}
}
#endif
