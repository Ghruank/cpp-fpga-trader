// Rebuilds every stock's order book from the ITCH messages.
#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "itch.hpp"
#include "levels.hpp"
#include "order_store.hpp"

template <class Levels = FlatLevels, class Orders = FlatOrderStore>
class BookBuilder {
 public:
  // These all stay at zero for a complete, correctly handled feed. A gap in the
  // feed or a bug in this class shows up here first.
  struct Errors {
    std::uint64_t unknown_ref = 0;
    std::uint64_t duplicate_ref = 0;
    std::uint64_t too_many_shares = 0;

    std::uint64_t total() const { return unknown_ref + duplicate_ref + too_many_shares; }
  };

  explicit BookBuilder(std::size_t expected_orders = 1 << 20)
      : books_(1 << 16), orders_(expected_orders) {}

  void operator()(const itch::AddOrder& m) {
    add(m.ref, m.header.locate, m.side, m.price, m.shares);
  }
  void operator()(const itch::OrderExecuted& m) { reduce(m.ref, m.shares); }
  void operator()(const itch::OrderCancel& m) { reduce(m.ref, m.shares); }

  void operator()(const itch::OrderDelete& m) {
    Order* order = orders_.find(m.ref);
    if (!order) [[unlikely]] { ++errors_.unknown_ref; return; }
    remove(order);
  }

  void operator()(const itch::OrderReplace& m) {
    Order* order = orders_.find(m.old_ref);
    if (!order) [[unlikely]] { ++errors_.unknown_ref; return; }
    const std::uint16_t locate = order->locate;
    const itch::Side side = order->side;
    remove(order);
    add(m.new_ref, locate, side, m.price, m.shares);
  }

  const Levels& levels(std::uint16_t locate, itch::Side side) const {
    return books_[locate][static_cast<std::size_t>(side)];
  }
  std::size_t open_orders() const { return orders_.size(); }
  const Errors& errors() const { return errors_; }

 private:
  Levels& side_of(const Order& o) { return books_[o.locate][static_cast<std::size_t>(o.side)]; }

  void add(std::uint64_t ref, std::uint16_t locate, itch::Side side, std::uint32_t price,
           std::uint32_t shares) {
    const Order order{ref, level_key(side, price), shares, locate, side};
    if (ref == 0 || !orders_.insert(order)) [[unlikely]] { ++errors_.duplicate_ref; return; }
    side_of(order).add_order(order.key, shares);
  }

  void reduce(std::uint64_t ref, std::uint32_t shares) {
    Order* order = orders_.find(ref);
    if (!order) [[unlikely]] { ++errors_.unknown_ref; return; }
    if (shares > order->shares) [[unlikely]] {
      ++errors_.too_many_shares;
      shares = order->shares;
    }
    if (shares == order->shares) {
      remove(order);
    } else {
      order->shares -= shares;
      side_of(*order).remove_shares(order->key, shares, false);
    }
  }

  void remove(Order* order) {
    side_of(*order).remove_shares(order->key, order->shares, true);
    orders_.erase(order);
  }

  std::vector<std::array<Levels, 2>> books_;  // indexed by stock locate, then side
  Orders orders_;
  Errors errors_;
};
