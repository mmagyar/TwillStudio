#pragma once
#include <cstddef>
#include <cstdint>

namespace twill::perf {

enum class AuditRole : uint8_t {
  Untracked = 0,
  Callback,
  SafeProducer,
  Producer,
  Helper,
  Teardown,
  Count,
};

enum class AuditOp : uint8_t {
  Allocation = 0,
  Free,
  BlockingLock,
  BlockingWait,
  Io,
  PollFail,
  Count,
};

enum class AuditSite : uint8_t {
  Heap = 0,
  HelperIdleWait,
  SafeProducerSpaceWait,
  SafeDeviceEmptyPoll,
  SafeDeviceSizeMismatch,
  SnapshotIncomingPoll,
  SnapshotOutgoingPoll,
  CommandPoll,
  MidiOutPoll,
  MutexLock,
  CondWait,
  SleepWait,
  SemaphoreWait,
  LibcIo,
  Count,
};

constexpr size_t kAuditRoleCount = size_t(AuditRole::Count);
constexpr size_t kAuditOpCount = size_t(AuditOp::Count);
constexpr size_t kAuditSiteCount = size_t(AuditSite::Count);

struct AuditMatrix {
  uint64_t count[kAuditRoleCount][kAuditOpCount][kAuditSiteCount] = {};
};

#if defined(TWILL_PERF_COUNTERS) && !defined(TWILL_PERF_GUEST)
AuditRole current_role();
void set_role(AuditRole role);
void record(AuditOp op, AuditSite site, uint64_t n = 1);
void record(AuditRole role, AuditOp op, AuditSite site, uint64_t n = 1);
void snapshot_audit(AuditMatrix& out);
void reset_audit();
#if defined(TWILL_PERF_AUDIT_WRAPS)
void* raw_heap_allocate(size_t size, size_t alignment);
void raw_heap_free(void* pointer) noexcept;
#endif
const char* audit_role_name(AuditRole role);
const char* audit_op_name(AuditOp op);
const char* audit_site_name(AuditSite site);
#else
inline AuditRole current_role() { return AuditRole::Untracked; }
inline void set_role(AuditRole) {}
inline void record(AuditOp, AuditSite, uint64_t = 1) {}
inline void record(AuditRole, AuditOp, AuditSite, uint64_t = 1) {}
inline void snapshot_audit(AuditMatrix&) {}
inline void reset_audit() {}
inline const char* audit_role_name(AuditRole) { return "untracked"; }
inline const char* audit_op_name(AuditOp) { return "none"; }
inline const char* audit_site_name(AuditSite) { return "none"; }
#endif

class AuditRoleScope {
 public:
  explicit AuditRoleScope(AuditRole role) : previous_(current_role()) { set_role(role); }
  ~AuditRoleScope() { set_role(previous_); }
  AuditRoleScope(const AuditRoleScope&) = delete;
  AuditRoleScope& operator=(const AuditRoleScope&) = delete;

 private:
  AuditRole previous_;
};

}
