#pragma once
#include <atomic>
#include <cstddef>

namespace twill {

template <size_t Slots>
class SafeSlotQueue {
 public:
  bool try_acquire_write(size_t& slot) {
    const size_t write = write_.load(std::memory_order_relaxed);
    if (write - read_.load(std::memory_order_acquire) >= Slots) return false;
    slot = write % Slots;
    return true;
  }

  void commit_write() { write_.fetch_add(1, std::memory_order_release); }

  bool try_acquire_read(size_t& slot) const {
    const size_t read = read_.load(std::memory_order_relaxed);
    if (read == write_.load(std::memory_order_acquire)) return false;
    slot = read % Slots;
    return true;
  }

  void release_read() { read_.fetch_add(1, std::memory_order_release); }

  size_t ready() const {
    const size_t write = write_.load(std::memory_order_acquire);
    const size_t read = read_.load(std::memory_order_acquire);
    return write > read ? write - read : 0;
  }

  size_t free_slots() const {
    const size_t ready_now = ready();
    return ready_now < Slots ? Slots - ready_now : 0;
  }

  void reset() {
    write_.store(0, std::memory_order_relaxed);
    read_.store(0, std::memory_order_relaxed);
  }

 private:
  std::atomic<size_t> write_{0};
  std::atomic<size_t> read_{0};
};

}
