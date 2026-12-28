// Two strategies and the machinery they share.
//
// ImbalanceTaker: when many more shares are bid than offered, the price tends to
// tick up next, so buy at the offer, hold for a fixed time, then get out. This is
// the trigger the FPGA runs. It pays the spread and a fee on every trade, so the
// prediction has to be worth more than that, and it has to arrive in time.
//
// MarketMaker: rests an order on each side and earns the spread when both trade.
// Its enemy is adverse selection: orders get filled most readily exactly when the
// price is about to move against them.
#pragma once

#include <cstdint>
#include <cstdlib>
#include <deque>
#include <functional>

#include "sim/exchange.hpp"
#include "trigger.hpp"

namespace sim {

struct Costs {  // dollars per share; a typical published Nasdaq fee schedule
  double taker_fee = 0.0030;
  double maker_rebate = 0.0020;
};

// Cash, position and how good the fills were.
class Ledger {
 public:
  explicit Ledger(Costs costs) : costs_(costs) {}

  void fill(const Fill& f) {
    const double value = f.shares * (f.price / 1e4);
    cash_ += f.side == Side::Buy ? -value : value;
    fees_ += f.shares * (f.maker ? -costs_.maker_rebate : costs_.taker_fee);
    position_ += f.side == Side::Buy ? std::int64_t{f.shares} : -std::int64_t{f.shares};
    shares_ += f.shares;
    fills_.push_back(f);
  }
  // Profit before fees, valuing what we hold at `mid` dollars.
  double gross(double mid) const { return cash_ + static_cast<double>(position_) * mid; }
  double net(double mid) const { return gross(mid) - fees_; }
  double fees() const { return fees_; }
  std::int64_t position() const { return position_; }
  std::uint64_t shares() const { return shares_; }
  const std::vector<Fill>& fills() const { return fills_; }

 private:
  Costs costs_;
  double cash_ = 0, fees_ = 0;
  std::int64_t position_ = 0;
  std::uint64_t shares_ = 0;
  std::vector<Fill> fills_;
};

inline double mid_of(const Quote& q) { return (q.bid_price + q.ask_price) / 2e4; }

class ImbalanceTaker {
 public:
  struct Config {
    TriggerConfig trigger;
    Time latency = 1000;             // from a message at the exchange to our order there
    Time hold = 1'000'000'000;       // how long to keep a position
  };

  ImbalanceTaker(const Config& config, Exchange& exchange, Ledger& ledger)
      : config_(config), trigger_(config.trigger), exchange_(exchange), ledger_(ledger) {
    exchange_.on_fill = [this](const Fill& f) {
      ledger_.fill(f);
      if (f.order == exit_order_) return;
      entries_.push_back(f);
      exits_.push_back({f.time + config_.hold, f.side, f.shares});
    };
    exchange_.on_done = [this](Time now, std::uint64_t id, std::uint32_t left) {
      if (id == exit_order_) {
        // Whatever could not be closed is still ours, and is tried again shortly.
        if (left) {
          exits_.push_front({now + 1'000'000, exit_side_, left});
          trigger_.adjust_position(exit_side_ == Side::Buy ? std::int64_t{left} : -std::int64_t{left});
        }
        exit_order_ = 0;
        return;
      }
      ++orders_;
      hits_ += left < config_.trigger.order_shares;
      // The trigger counts orders as positions when it sends them, so take back
      // what did not trade.
      trigger_.adjust_position(sides_.front() == Side::Buy ? -std::int64_t{left} : left);
      sides_.pop_front();
    };
  }

  void on_quote(Time now, const Quote& q, bool open) {
    if (!exits_.empty() && exit_order_ == 0 && (exits_.front().due <= now || !open_until(now))) {
      const Exit e = exits_.front();
      exits_.pop_front();
      exit_side_ = e.side;
      const Side side = e.side == Side::Buy ? Side::Sell : Side::Buy;
      const std::uint32_t price = side == Side::Buy ? q.ask_price : q.bid_price;
      if (price == 0) { exits_.push_front(e); return; }
      // Priced a little through the market: getting out matters more than a cent.
      exit_order_ = exchange_.send(now + config_.latency, side, e.shares,
                                   side == Side::Buy ? price + 200 : price - 200, false);
      trigger_.adjust_position(side == Side::Buy ? e.shares : -std::int64_t{e.shares});
    }
    const Decision d = trigger_.on_quote(q, open && open_until(now));
    if (!d.fire) return;
    sides_.push_back(d.side);
    exchange_.send(now + config_.latency, d.side, config_.trigger.order_shares, d.price, false);
  }

  // Stops opening positions here, and closes what is left.
  void close_at(Time t) { close_at_ = t; }

  std::uint64_t orders() const { return orders_; }
  // How many of our orders found at least one share still there.
  double hit_rate() const {
    return orders_ ? static_cast<double>(hits_) / static_cast<double>(orders_) : 0;
  }
  const std::vector<Fill>& entries() const { return entries_; }

 private:
  struct Exit { Time due; Side side; std::uint32_t shares; };
  bool open_until(Time now) const { return now < close_at_; }

  Config config_;
  Trigger trigger_;
  Exchange& exchange_;
  Ledger& ledger_;
  Time close_at_ = UINT64_MAX;
  std::deque<Exit> exits_;
  std::deque<Side> sides_;  // of orders on their way, oldest first
  std::uint64_t exit_order_ = 0;
  Side exit_side_ = Side::Buy;
  std::uint64_t orders_ = 0, hits_ = 0;
  std::vector<Fill> entries_;
};

class MarketMaker {
 public:
  struct Config {
    std::uint32_t shares = 100;
    std::int64_t max_position = 500;
    Time latency = 1000;
    double min_ratio = 0.0;  // skip a side when it holds less than this share of the book
  };

  MarketMaker(const Config& config, Exchange& exchange, Ledger& ledger)
      : config_(config), exchange_(exchange), ledger_(ledger) {
    exchange_.on_fill = [this](const Fill& f) {
      ledger_.fill(f);
      on_trade(f);
    };
    exchange_.on_done = [this](Time, std::uint64_t id, std::uint32_t) {
      for (Working& w : working_)
        if (w.id == id) w = {};
    };
  }
  std::function<void(const Fill&)> on_trade = [](const Fill&) {};

  void on_quote(Time now, const Quote& q, bool open) {
    const bool usable = open && now < close_at_ && q.bid_price && q.ask_price > q.bid_price;
    const double total = static_cast<double>(q.bid_shares) + q.ask_shares;
    for (const Side side : {Side::Buy, Side::Sell}) {
      const bool buy = side == Side::Buy;
      const std::int64_t room = config_.max_position + (buy ? -ledger_.position() : ledger_.position());
      // Few shares on our side of the book mean the price is likely to run us over.
      const double support = usable ? (buy ? q.bid_shares : q.ask_shares) / total : 0;
      const bool want = usable && room >= config_.shares && support >= config_.min_ratio;
      const std::uint32_t price = buy ? q.bid_price : q.ask_price;
      Working& w = working_[static_cast<std::size_t>(side)];
      if (w.id && !w.cancelling && (!want || w.price != price)) {
        exchange_.cancel(now + config_.latency, w.id);
        w.cancelling = true;
      }
      // Never two orders on one side, so a new one waits for the old one to go.
      if (!w.id && want)
        w = {exchange_.send(now + config_.latency, side, config_.shares, price, true), price, false};
    }
  }
  void close_at(Time t) { close_at_ = t; }
  const std::vector<Fill>& entries() const { return ledger_.fills(); }

 private:
  struct Working {
    std::uint64_t id = 0;
    std::uint32_t price = 0;
    bool cancelling = false;
  };
  Config config_;
  Exchange& exchange_;
  Ledger& ledger_;
  Working working_[2];
  Time close_at_ = UINT64_MAX;
};

}  // namespace sim
