// The fast decision: does the current best bid/offer justify an order right now?
//
// This is the logic that exists twice, here and in rtl/trigger.sv, so it is kept
// to what hardware does in one or two clock cycles: compares and small multiplies.
// The slow path (strategy code) chooses the settings.
#pragma once

#include <cstdint>

#include "itch.hpp"

struct Quote {
  std::uint32_t bid_price = 0, ask_price = 0;  // 0 means that side is empty
  std::uint32_t bid_shares = 0, ask_shares = 0;

  bool operator==(const Quote&) const = default;
};

struct TriggerConfig {
  bool enabled = false;
  std::uint8_t ratio = 4;            // one side must be this many times the other
  std::uint32_t max_spread = 100;    // in $0.0001, so 100 is one cent
  std::uint32_t order_shares = 100;
  std::uint32_t min_price = 0;       // never trade outside this range
  std::uint32_t max_price = UINT32_MAX;
  std::uint32_t max_position = 1000; // shares, long or short, counting orders in flight
};

struct Decision {
  bool fire = false;
  itch::Side side = itch::Side::Buy;
  std::uint32_t price = 0;
};

class Trigger {
 public:
  explicit Trigger(TriggerConfig config = {}) : config_(config) {}

  // Fires once when the condition becomes true, and re-arms when it stops being
  // true. Without that, one imbalance would send an order on every update.
  Decision on_quote(const Quote& q, bool market_open = true) {
    const bool usable = q.bid_price != 0 && q.ask_price > q.bid_price &&
                        q.ask_price - q.bid_price <= config_.max_spread;
    const bool buy = usable && std::uint64_t{q.bid_shares} >=
                                   std::uint64_t{config_.ratio} * q.ask_shares;
    const bool sell = usable && !buy && std::uint64_t{q.ask_shares} >=
                                            std::uint64_t{config_.ratio} * q.bid_shares;
    const State state = buy ? State::Buy : sell ? State::Sell : State::Idle;
    const bool changed = state != state_;
    state_ = state;
    if (!changed || state == State::Idle || !config_.enabled || !market_open) return {};

    const std::uint32_t price = buy ? q.ask_price : q.bid_price;
    if (price < config_.min_price || price > config_.max_price) return {};
    const std::int64_t after =
        position_ + (buy ? 1 : -1) * static_cast<std::int64_t>(config_.order_shares);
    if (after > config_.max_position || -after > config_.max_position) return {};
    position_ = after;
    return {true, buy ? itch::Side::Buy : itch::Side::Sell, price};
  }

  void configure(const TriggerConfig& config) { config_ = config; }
  // The slow path corrects the position when an order did not (fully) trade.
  void adjust_position(std::int64_t delta) { position_ += delta; }
  std::int64_t position() const { return position_; }
  const TriggerConfig& config() const { return config_; }

 private:
  enum class State : std::uint8_t { Idle, Buy, Sell };
  TriggerConfig config_;
  State state_ = State::Idle;
  std::int64_t position_ = 0;
};
