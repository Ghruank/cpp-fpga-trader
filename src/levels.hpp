// The price levels on one side of one stock's book.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <vector>

#include "itch.hpp"

// The best bid is the highest price but the best ask is the lowest. Flipping the
// bits of ask prices makes "larger key" mean "better price" on both sides, so
// one piece of code serves both without branching on the side.
inline std::uint32_t level_key(itch::Side side, std::uint32_t price) {
  return side == itch::Side::Buy ? price : ~price;
}
inline std::uint32_t level_price(itch::Side side, std::uint32_t key) {
  return level_key(side, key);  // flipping twice restores the price
}

struct Level {
  std::uint32_t key;
  std::uint32_t orders;
  std::uint64_t shares;

  bool operator==(const Level&) const = default;
};

// A sorted array with the best price at the back. Most activity is close to the
// best price, so searches are short and inserting there moves few elements.
//
// The search walks from the best price, and after `kWalk` steps gives up and uses
// binary search on the rest. Popular stocks have thousands of levels, and a few
// orders do land far away from the action.
template <std::size_t kWalk>
class SortedLevels {
 public:
  void add_order(std::uint32_t key, std::uint32_t shares) {
    const std::size_t i = upper(key);
    if (i > 0 && levels_[i - 1].key == key) {
      ++levels_[i - 1].orders;
      levels_[i - 1].shares += shares;
    } else {
      levels_.insert(levels_.begin() + static_cast<std::ptrdiff_t>(i), Level{key, 1, shares});
    }
  }

  // The level must exist: callers only pass keys of orders resting in the book.
  void remove_shares(std::uint32_t key, std::uint32_t shares, bool order_done) {
    const std::size_t i = upper(key) - 1;
    levels_[i].shares -= shares;
    levels_[i].orders -= order_done;
    if (levels_[i].orders == 0) levels_.erase(levels_.begin() + static_cast<std::ptrdiff_t>(i));
  }

  std::size_t size() const { return levels_.size(); }
  const Level* best() const { return levels_.empty() ? nullptr : &levels_.back(); }

  // Visits levels from best to worst.
  template <class F>
  void for_each(F&& f) const {
    for (std::size_t i = levels_.size(); i-- > 0;) f(levels_[i]);
  }

 private:
  // Index just past the last level whose key is <= `key`.
  std::size_t upper(std::uint32_t key) const {
    std::size_t i = levels_.size();
    const std::size_t stop = i > kWalk ? i - kWalk : 0;
    while (i > stop && levels_[i - 1].key > key) --i;
    if (i > stop || i == 0) return i;
    const auto end = levels_.begin() + static_cast<std::ptrdiff_t>(i);
    return static_cast<std::size_t>(
        std::upper_bound(levels_.begin(), end, key,
                         [](std::uint32_t k, const Level& l) { return k < l.key; }) - levels_.begin());
  }

  std::vector<Level> levels_;
};

using FlatLevels = SortedLevels<16>;
using WalkingLevels = SortedLevels<SIZE_MAX>;  // never gives up walking

// The textbook version, kept to compare against.
class MapLevels {
 public:
  void add_order(std::uint32_t key, std::uint32_t shares) {
    Level& level = levels_.try_emplace(key, Level{key, 0, 0}).first->second;
    ++level.orders;
    level.shares += shares;
  }
  void remove_shares(std::uint32_t key, std::uint32_t shares, bool order_done) {
    const auto it = levels_.find(key);
    it->second.shares -= shares;
    it->second.orders -= order_done;
    if (it->second.orders == 0) levels_.erase(it);
  }
  std::size_t size() const { return levels_.size(); }
  const Level* best() const { return levels_.empty() ? nullptr : &levels_.begin()->second; }
  template <class F>
  void for_each(F&& f) const {
    for (const auto& [key, level] : levels_) f(level);
  }

 private:
  std::map<std::uint32_t, Level, std::greater<>> levels_;
};
