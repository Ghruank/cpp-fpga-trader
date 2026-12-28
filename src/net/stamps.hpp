// Shared memory where the feed server notes when it sent each message, so other
// processes on this machine can measure latency without changing the protocol.
#pragma once

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <string>
#include <system_error>

class Stamps {
 public:
  explicit Stamps(const std::string& path) {
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0 || ::ftruncate(fd, kBytes) != 0)
      throw std::system_error(errno, std::generic_category(), path);
    void* p = ::mmap(nullptr, kBytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, 0);
    ::close(fd);
    if (p == MAP_FAILED) throw std::system_error(errno, std::generic_category(), path);
    slots_ = static_cast<Slot*>(p);
  }
  ~Stamps() { ::munmap(slots_, kBytes); }
  Stamps(const Stamps&) = delete;
  Stamps& operator=(const Stamps&) = delete;

  void put(std::uint64_t sequence, std::uint64_t ticks) {
    Slot& s = slots_[sequence % kSlots];
    s.ticks.store(ticks, std::memory_order_relaxed);
    s.sequence.store(sequence, std::memory_order_release);
  }
  // 0 if the stamp has already been overwritten by a later message.
  std::uint64_t get(std::uint64_t sequence) const {
    const Slot& s = slots_[sequence % kSlots];
    if (s.sequence.load(std::memory_order_acquire) != sequence) return 0;
    return s.ticks.load(std::memory_order_relaxed);
  }

 private:
  struct Slot {
    std::atomic<std::uint64_t> sequence, ticks;
  };
  static constexpr std::size_t kSlots = 1 << 18;
  static constexpr std::size_t kBytes = kSlots * sizeof(Slot);
  Slot* slots_;
};
