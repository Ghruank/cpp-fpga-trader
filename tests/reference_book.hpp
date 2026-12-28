// A deliberately simple order book used to check the fast one. It shares only the
// message decoder with it: it stores real prices, keeps every order in its level,
// and recomputes totals from the orders themselves.
#pragma once

#include <cstdint>
#include <map>
#include <vector>

#include "itch.hpp"

class ReferenceBook {
 public:
  struct LevelView {
    std::uint32_t price;
    std::uint32_t orders;
    std::uint64_t shares;
    bool operator==(const LevelView&) const = default;
  };

  void operator()(const itch::AddOrder& m) {
    where_[m.ref] = {m.header.locate, m.side, m.price};
    book(m.header.locate, m.side)[m.price][m.ref] = m.shares;
  }
  void operator()(const itch::OrderExecuted& m) { take(m.ref, m.shares); }
  void operator()(const itch::OrderCancel& m) { take(m.ref, m.shares); }
  void operator()(const itch::OrderDelete& m) { drop(m.ref); }
  void operator()(const itch::OrderReplace& m) {
    const Where w = where_.at(m.old_ref);
    drop(m.old_ref);
    where_[m.new_ref] = {w.locate, w.side, m.price};
    book(w.locate, w.side)[m.price][m.new_ref] = m.shares;
  }

  // Up to `depth` levels, best first.
  std::vector<LevelView> levels(std::uint16_t locate, itch::Side side, std::size_t depth) {
    std::vector<LevelView> out;
    const auto view = [&](const auto& level) {
      std::uint64_t shares = 0;
      for (const auto& [ref, n] : level.second) shares += n;
      out.push_back({level.first, static_cast<std::uint32_t>(level.second.size()), shares});
    };
    const Prices& prices = book(locate, side);
    if (side == itch::Side::Buy) {
      for (auto it = prices.rbegin(); it != prices.rend() && out.size() < depth; ++it) view(*it);
    } else {
      for (auto it = prices.begin(); it != prices.end() && out.size() < depth; ++it) view(*it);
    }
    return out;
  }

  // The stock an open order belongs to, or -1 if there is no such order.
  int locate_of(std::uint64_t ref) const {
    const auto it = where_.find(ref);
    return it == where_.end() ? -1 : it->second.locate;
  }
  std::size_t open_orders() const { return where_.size(); }

 private:
  struct Where {
    std::uint16_t locate;
    itch::Side side;
    std::uint32_t price;
  };
  using Prices = std::map<std::uint32_t, std::map<std::uint64_t, std::uint32_t>>;

  Prices& book(std::uint16_t locate, itch::Side side) {
    return books_[{locate, side == itch::Side::Sell}];
  }

  void take(std::uint64_t ref, std::uint32_t shares) {
    const Where w = where_.at(ref);
    std::uint32_t& left = book(w.locate, w.side).at(w.price).at(ref);
    if (left <= shares) {
      drop(ref);
    } else {
      left -= shares;
    }
  }

  void drop(std::uint64_t ref) {
    const Where w = where_.at(ref);
    Prices& prices = book(w.locate, w.side);
    prices.at(w.price).erase(ref);
    if (prices.at(w.price).empty()) prices.erase(w.price);
    where_.erase(ref);
  }

  std::map<std::uint64_t, Where> where_;
  std::map<std::pair<std::uint16_t, bool>, Prices> books_;
};
