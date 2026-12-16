#include "perf/RealtimeAudit.h"

#if defined(TWILL_PERF_COUNTERS) && !defined(TWILL_PERF_GUEST)

#include <atomic>
#include <cstdlib>
#include <new>

namespace twill::perf {
namespace {

std::atomic<uint64_t> g_audit[kAuditRoleCount][kAuditOpCount][kAuditSiteCount];
thread_local AuditRole g_role = AuditRole::Untracked;

}

void* tracked_allocate(size_t size, size_t alignment) {
  if (size == 0) size = 1;
#if defined(TWILL_PERF_AUDIT_WRAPS)
  void* pointer = raw_heap_allocate(size, alignment);
  if (!pointer) std::abort();
  record(AuditOp::Allocation, AuditSite::Heap);
  return pointer;
#else
  void* pointer = nullptr;
  if (alignment <= alignof(std::max_align_t)) {
    pointer = std::malloc(size);
  } else if (posix_memalign(&pointer, alignment, size) != 0) {
    pointer = nullptr;
  }
  if (!pointer) std::abort();
  record(AuditOp::Allocation, AuditSite::Heap);
  return pointer;
#endif
}

void tracked_free(void* pointer) noexcept {
  if (!pointer) return;
  record(AuditOp::Free, AuditSite::Heap);
#if defined(TWILL_PERF_AUDIT_WRAPS)
  raw_heap_free(pointer);
#else
  std::free(pointer);
#endif
}

AuditRole current_role() { return g_role; }
void set_role(AuditRole role) { g_role = role; }

void record(AuditOp op, AuditSite site, uint64_t n) { record(current_role(), op, site, n); }

void record(AuditRole role, AuditOp op, AuditSite site, uint64_t n) {
  const size_t r = size_t(role);
  const size_t o = size_t(op);
  const size_t s = size_t(site);
  if (r >= kAuditRoleCount || o >= kAuditOpCount || s >= kAuditSiteCount) return;
  if (role == AuditRole::Untracked) return;
  g_audit[r][o][s].fetch_add(n, std::memory_order_relaxed);
}

void snapshot_audit(AuditMatrix& out) {
  for (size_t r = 0; r < kAuditRoleCount; ++r)
    for (size_t o = 0; o < kAuditOpCount; ++o)
      for (size_t s = 0; s < kAuditSiteCount; ++s)
        out.count[r][o][s] = g_audit[r][o][s].load(std::memory_order_relaxed);
}

void reset_audit() {
  for (size_t r = 0; r < kAuditRoleCount; ++r)
    for (size_t o = 0; o < kAuditOpCount; ++o)
      for (size_t s = 0; s < kAuditSiteCount; ++s)
        g_audit[r][o][s].store(0, std::memory_order_relaxed);
}

const char* audit_role_name(AuditRole role) {
  switch (role) {
    case AuditRole::Untracked: return "untracked";
    case AuditRole::Callback: return "callback";
    case AuditRole::SafeProducer: return "safe_producer";
    case AuditRole::Producer: return "producer";
    case AuditRole::Helper: return "helper";
    case AuditRole::Teardown: return "teardown";
    case AuditRole::Count: return "count";
  }
  return "unknown";
}

const char* audit_op_name(AuditOp op) {
  switch (op) {
    case AuditOp::Allocation: return "allocation";
    case AuditOp::Free: return "free";
    case AuditOp::BlockingLock: return "blocking_lock";
    case AuditOp::BlockingWait: return "blocking_wait";
    case AuditOp::Io: return "io";
    case AuditOp::PollFail: return "poll_fail";
    case AuditOp::Count: return "count";
  }
  return "unknown";
}

const char* audit_site_name(AuditSite site) {
  switch (site) {
    case AuditSite::Heap: return "heap";
    case AuditSite::HelperIdleWait: return "helper_idle_wait";
    case AuditSite::SafeProducerSpaceWait: return "safe_producer_space_wait";
    case AuditSite::SafeDeviceEmptyPoll: return "safe_device_empty_poll";
    case AuditSite::SafeDeviceSizeMismatch: return "safe_device_size_mismatch";
    case AuditSite::SnapshotIncomingPoll: return "snapshot_incoming_poll";
    case AuditSite::SnapshotOutgoingPoll: return "snapshot_outgoing_poll";
    case AuditSite::CommandPoll: return "command_poll";
    case AuditSite::MidiOutPoll: return "midi_out_poll";
    case AuditSite::MutexLock: return "mutex_lock";
    case AuditSite::CondWait: return "cond_wait";
    case AuditSite::SleepWait: return "sleep_wait";
    case AuditSite::SemaphoreWait: return "semaphore_wait";
    case AuditSite::LibcIo: return "libc_io";
    case AuditSite::Count: return "count";
  }
  return "unknown";
}

}

void* operator new(std::size_t size) { return twill::perf::tracked_allocate(size, alignof(std::max_align_t)); }
void* operator new[](std::size_t size) { return twill::perf::tracked_allocate(size, alignof(std::max_align_t)); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
#if defined(TWILL_PERF_AUDIT_WRAPS)
  void* pointer = twill::perf::raw_heap_allocate(size ? size : 1, alignof(std::max_align_t));
#else
  void* pointer = std::malloc(size ? size : 1);
#endif
  if (pointer) twill::perf::record(twill::perf::AuditOp::Allocation, twill::perf::AuditSite::Heap);
  return pointer;
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
#if defined(TWILL_PERF_AUDIT_WRAPS)
  void* pointer = twill::perf::raw_heap_allocate(size ? size : 1, alignof(std::max_align_t));
#else
  void* pointer = std::malloc(size ? size : 1);
#endif
  if (pointer) twill::perf::record(twill::perf::AuditOp::Allocation, twill::perf::AuditSite::Heap);
  return pointer;
}
void* operator new(std::size_t size, std::align_val_t alignment) {
  return twill::perf::tracked_allocate(size, std::size_t(alignment));
}
void* operator new[](std::size_t size, std::align_val_t alignment) {
  return twill::perf::tracked_allocate(size, std::size_t(alignment));
}
void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
  void* pointer = nullptr;
  if (posix_memalign(&pointer, std::size_t(alignment), size ? size : 1) != 0) return nullptr;
  twill::perf::record(twill::perf::AuditOp::Allocation, twill::perf::AuditSite::Heap);
  return pointer;
}
void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
  void* pointer = nullptr;
  if (posix_memalign(&pointer, std::size_t(alignment), size ? size : 1) != 0) return nullptr;
  twill::perf::record(twill::perf::AuditOp::Allocation, twill::perf::AuditSite::Heap);
  return pointer;
}
void operator delete(void* pointer) noexcept { twill::perf::tracked_free(pointer); }
void operator delete[](void* pointer) noexcept { twill::perf::tracked_free(pointer); }
void operator delete(void* pointer, std::size_t) noexcept { twill::perf::tracked_free(pointer); }
void operator delete[](void* pointer, std::size_t) noexcept { twill::perf::tracked_free(pointer); }
void operator delete(void* pointer, std::align_val_t) noexcept { twill::perf::tracked_free(pointer); }
void operator delete[](void* pointer, std::align_val_t) noexcept { twill::perf::tracked_free(pointer); }
void operator delete(void* pointer, std::size_t, std::align_val_t) noexcept { twill::perf::tracked_free(pointer); }
void operator delete[](void* pointer, std::size_t, std::align_val_t) noexcept { twill::perf::tracked_free(pointer); }
void operator delete(void* pointer, const std::nothrow_t&) noexcept { twill::perf::tracked_free(pointer); }
void operator delete[](void* pointer, const std::nothrow_t&) noexcept { twill::perf::tracked_free(pointer); }
void operator delete(void* pointer, std::align_val_t, const std::nothrow_t&) noexcept { twill::perf::tracked_free(pointer); }
void operator delete[](void* pointer, std::align_val_t, const std::nothrow_t&) noexcept { twill::perf::tracked_free(pointer); }

#endif
