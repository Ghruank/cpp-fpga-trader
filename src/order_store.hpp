// Order reference number -> resting order.
//
// Only "add" messages say which stock, side and price an order has. Every later
// message carries just the reference number, so each one starts with a lookup.
#pragma once

#include <sys/mman.h>

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <system_error>
#include <unordered_map>
#include <utility>

#include "itch.hpp"

struct Order {
  std::uint64_t ref = 0;  // 0 marks an empty slot; Nasdaq never uses it for an order
  std::uint32_t key = 0;  // see level_key() in levels.hpp
  std::uint32_t shares = 0;
  std::uint16_t locate = 0;
  itch::Side side = itch::Side::Buy;
};
static_assert(sizeof(Order) == 24);

// A zero-filled array straight from the kernel, optionally in 2 MB pages. A lookup
// in a table of 4 KB pages usually misses the TLB, the CPU's small cache of page
// addresses, as well as the data cache; with big pages it rarely does.
class OrderArray {
 public:
  enum class Pages { Small, Huge, Untouched };  // Untouched: wait for first use

  explicit OrderArray(std::size_t n, Pages pages) : size_(n) {
    void* p = ::mmap(nullptr, bytes(), PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) throw std::system_error(errno, std::generic_category(), "mmap");
    data_ = static_cast<Order*>(p);
    if (pages == Pages::Untouched) return;
    // Asked for either way, because the system's default differs between machines.
    ::madvise(p, bytes(), pages == Pages::Huge ? MADV_HUGEPAGE : MADV_NOHUGEPAGE);
    ::madvise(p, bytes(), MADV_POPULATE_WRITE);  // now, not during trading
  }
  ~OrderArray() { if (data_) ::munmap(data_, bytes()); }
  OrderArray(const OrderArray& o) : OrderArray(o.size_, Pages::Huge) {
    std::copy_n(o.data_, size_, data_);
  }
  OrderArray(OrderArray&& o) noexcept : data_(std::exchange(o.data_, nullptr)), size_(o.size_) {}
  OrderArray& operator=(OrderArray o) noexcept {
    std::swap(data_, o.data_);
    std::swap(size_, o.size_);
    return *this;
  }

  Order& operator[](std::size_t i) { return data_[i]; }
  Order* data() { return data_; }
  std::size_t size() const { return size_; }

 private:
  std::size_t bytes() const { return size_ * sizeof(Order); }
  Order* data_;
  std::size_t size_;
};

// Open addressing with linear probing: one array, no pointer to chase, and a
// collision usually lands in the cache line that is already loaded.
class FlatOrderStore {
 public:
  explicit FlatOrderStore(std::size_t expected = 1 << 20,
                          OrderArray::Pages pages = OrderArray::Pages::Huge)
      : slots_(std::bit_ceil(expected * 2), pages), mask_(slots_.size() - 1),
        shift_(64 - std::countr_zero(slots_.size())) {}

  Order* find(std::uint64_t ref) {
    for (std::size_t i = home(ref);; i = (i + 1) & mask_) {
      if (slots_[i].ref == ref) return &slots_[i];
      if (slots_[i].ref == 0) return nullptr;
    }
  }

  // Returns false if the reference number is already present.
  bool insert(const Order& order) {
    if ((size_ + 1) * 2 > slots_.size()) [[unlikely]] grow();
    std::size_t i = home(order.ref);
    for (; slots_[i].ref != 0; i = (i + 1) & mask_)
      if (slots_[i].ref == order.ref) return false;
    slots_[i] = order;
    ++size_;
    return true;
  }

  // Closes the gap by moving later entries back, so lookups never have to step
  // over "deleted" markers. Those would pile up over a day of adds and deletes.
  void erase(Order* order) {
    std::size_t hole = static_cast<std::size_t>(order - slots_.data());
    for (std::size_t i = (hole + 1) & mask_; slots_[i].ref != 0; i = (i + 1) & mask_) {
      const std::size_t from_home = (i - home(slots_[i].ref)) & mask_;
      const std::size_t from_hole = (i - hole) & mask_;
      if (from_home >= from_hole) {
        slots_[hole] = slots_[i];
        hole = i;
      }
    }
    slots_[hole].ref = 0;
    --size_;
  }

  std::size_t size() const { return size_; }

 private:
  std::size_t home(std::uint64_t ref) const {
    return static_cast<std::size_t>((ref * 0x9E3779B97F4A7C15ull) >> shift_);
  }

  void grow() {
    OrderArray old = std::exchange(slots_, OrderArray(slots_.size() * 2, OrderArray::Pages::Huge));
    mask_ = slots_.size() - 1;
    --shift_;
    size_ = 0;
    for (std::size_t i = 0; i < old.size(); ++i)
      if (old[i].ref != 0) insert(old[i]);
  }

  OrderArray slots_;
  std::size_t mask_;
  int shift_;
  std::size_t size_ = 0;
};

struct SmallPageOrderStore : FlatOrderStore {
  explicit SmallPageOrderStore(std::size_t expected = 1 << 20)
      : FlatOrderStore(expected, OrderArray::Pages::Small) {}
};

// No hashing at all: the reference number is the array index. Nasdaq hands the
// numbers out in roughly increasing order, about a third of them to visible
// orders, so the array is sparse but not absurdly so. The price is memory that is
// never reused: 24 bytes for every number ever issued that day.
class DirectOrderStore {
 public:
  explicit DirectOrderStore(std::size_t = 0) : slots_(kMax, OrderArray::Pages::Untouched) {}

  Order* find(std::uint64_t ref) {
    return ref < kMax && slots_[ref].ref ? &slots_[ref] : nullptr;
  }
  bool insert(const Order& order) {
    if (order.ref >= kMax || slots_[order.ref].ref) return false;
    slots_[order.ref] = order;
    ++size_;
    return true;
  }
  void erase(Order* order) {
    order->ref = 0;
    --size_;
  }
  std::size_t size() const { return size_; }

 private:
  static constexpr std::size_t kMax = std::size_t{1} << 30;  // address space, not memory
  OrderArray slots_;
  std::size_t size_ = 0;
};

// The textbook version, kept to compare against.
class StdOrderStore {
 public:
  explicit StdOrderStore(std::size_t expected = 1 << 20) { map_.reserve(expected); }

  Order* find(std::uint64_t ref) {
    const auto it = map_.find(ref);
    return it == map_.end() ? nullptr : &it->second;
  }
  bool insert(const Order& order) { return map_.emplace(order.ref, order).second; }
  void erase(Order* order) { map_.erase(map_.find(order->ref)); }
  std::size_t size() const { return map_.size(); }

 private:
  std::unordered_map<std::uint64_t, Order> map_;
};
