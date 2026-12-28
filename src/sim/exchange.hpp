// Replays a day of history and works out what would have happened to our orders.
//
// History cannot react to us, so this answers "would this order have traded?",
// not "how would others have responded?". The rules, all chosen to avoid
// flattering the strategy:
//
//  * An order reaches the exchange only after its latency has passed, and meets
//    whatever the book looks like by then.
//  * Taking: trades with the visible shares at our limit or better, and no more.
//    Shares we took are remembered, so the same ones cannot be taken twice.
//  * Resting: joins the back of the queue. ITCH identifies every order, so the
//    shares ahead of us are known exactly: they shrink when an order ahead of us
//    trades or is cancelled, and never because of orders behind us. We trade only
//    when somebody behind us does, or when the market trades through our price.
#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <queue>
#include <unordered_map>
#include <vector>

#include "itch.hpp"
#include "trading_core.hpp"

namespace sim {

using Time = std::uint64_t;  // nanoseconds since midnight
using itch::Side;

struct Fill {
  Time time;
  std::uint64_t order;
  Side side;
  std::uint32_t shares;
  std::uint32_t price;
  bool maker;  // our order was resting; makers earn a rebate, takers pay a fee
};

// How a resting order gets filled.
enum class QueueModel {
  Exact,       // the rules above
  Optimistic,  // the common shortcut: any trade at our price fills us
};

class Exchange {
 public:
  using OnFill = std::function<void(const Fill&)>;
  // Called when an order can no longer trade: `left` shares were never filled.
  using OnDone = std::function<void(Time, std::uint64_t order, std::uint32_t left)>;

  Exchange(std::uint16_t locate, QueueModel model) : locate_(locate), model_(model) {}

  OnFill on_fill = [](const Fill&) {};
  OnDone on_done = [](Time, std::uint64_t, std::uint32_t) {};

  // Orders and cancels take effect at `arrives`, which must not be in the past.
  std::uint64_t send(Time arrives, Side side, std::uint32_t shares, std::uint32_t price, bool rest) {
    const std::uint64_t id = ++last_id_;
    inbox_.push({arrives, ++inbox_order_, id, side, shares, price, rest, false});
    return id;
  }
  void cancel(Time arrives, std::uint64_t id) {
    inbox_.push({arrives, ++inbox_order_, id, Side::Buy, 0, 0, false, true});
  }

  // Handles everything of ours that arrives before `now`.
  void advance_to(Time now) {
    while (!inbox_.empty() && inbox_.top().time < now) {
      const Action a = inbox_.top();
      inbox_.pop();
      if (a.cancel) cancel_now(a.time, a.id);
      else accept(a);
    }
  }

  // --- history, one message at a time ---

  void operator()(const itch::AddOrder& m) {
    if (m.header.locate != locate_) return;
    advance_to(m.header.timestamp);
    add(m.header.timestamp, m.ref, m.side, m.shares, m.price);
  }
  void operator()(const itch::OrderExecuted& m) {
    if (m.header.locate != locate_) return;
    advance_to(m.header.timestamp);
    const auto it = orders_.find(m.ref);
    if (it == orders_.end()) return;
    const Historic h = it->second;
    // First, because we may be ahead of the order that traded.
    traded(m.header.timestamp, h, m.shares);
    reduce(m.ref, m.shares);
  }
  void operator()(const itch::OrderCancel& m) {
    if (m.header.locate != locate_) return;
    advance_to(m.header.timestamp);
    reduce(m.ref, m.shares);
  }
  void operator()(const itch::OrderDelete& m) {
    if (m.header.locate != locate_) return;
    advance_to(m.header.timestamp);
    reduce(m.ref, UINT32_MAX);
  }
  void operator()(const itch::OrderReplace& m) {
    if (m.header.locate != locate_) return;
    advance_to(m.header.timestamp);
    const auto it = orders_.find(m.old_ref);
    if (it == orders_.end()) return;
    const Side side = it->second.side;
    reduce(m.old_ref, UINT32_MAX);
    add(m.header.timestamp, m.new_ref, side, m.shares, m.price);
  }

  Quote quote() const { return quote_of(levels_[0], levels_[1]); }
  // Shares in front of a resting order; for tests and analysis.
  std::uint64_t ahead_of(std::uint64_t id) const {
    for (const Resting& r : resting_) if (r.id == id) return r.ahead;
    return 0;
  }
  std::size_t resting() const { return resting_.size(); }

 private:
  struct Historic {
    std::uint64_t arrival;  // position in the order of arrival, for queue priority
    Side side;
    std::uint32_t shares;
    std::uint32_t price;
  };
  struct Resting {
    std::uint64_t id;
    std::uint64_t arrival;
    Side side;
    std::uint32_t shares;
    std::uint32_t price;
    std::uint64_t ahead;
  };
  struct Action {
    Time time;
    std::uint64_t order;  // ties are handled in the order they were sent
    std::uint64_t id;
    Side side;
    std::uint32_t shares, price;
    bool rest, cancel;
    bool operator>(const Action& o) const {
      return time != o.time ? time > o.time : order > o.order;
    }
  };

  static bool better_or_equal(Side side, std::uint32_t a, std::uint32_t b) {
    return level_key(side, a) >= level_key(side, b);
  }
  static Side other(Side s) { return s == Side::Buy ? Side::Sell : Side::Buy; }
  FlatLevels& levels(Side s) { return levels_[static_cast<std::size_t>(s)]; }

  void add(Time now, std::uint64_t ref, Side side, std::uint32_t shares, std::uint32_t price) {
    // A historic order priced to trade against us would have done so on arrival.
    for (std::size_t i = 0; i < resting_.size();) {
      Resting& r = resting_[i];
      if (r.side != side && better_or_equal(side, price, r.price)) {
        if (fill_resting(now, i, shares)) continue;  // removed: `i` is the next one
      }
      ++i;
    }
    orders_[ref] = {++arrivals_, side, shares, price};
    levels(side).add_order(level_key(side, price), shares);
  }

  void reduce(std::uint64_t ref, std::uint32_t shares) {
    const auto it = orders_.find(ref);
    if (it == orders_.end()) return;
    Historic& h = it->second;
    shares = std::min(shares, h.shares);
    for (Resting& r : resting_)
      if (r.side == h.side && r.price == h.price && h.arrival < r.arrival)
        r.ahead -= std::min<std::uint64_t>(r.ahead, shares);
    const bool done = shares == h.shares;
    levels(h.side).remove_shares(level_key(h.side, h.price), shares, done);
    taken_forget(h.side, h.price, shares);
    if (done) orders_.erase(it);
    else h.shares -= shares;
  }

  // `shares` of a historic resting order were bought or sold by somebody.
  void traded(Time now, const Historic& h, std::uint32_t shares) {
    for (std::size_t i = 0; i < resting_.size();) {
      Resting& r = resting_[i];
      bool fills = false;
      if (r.side == h.side) {
        if (r.price == h.price)
          fills = model_ == QueueModel::Optimistic || h.arrival > r.arrival;
        else  // the trade happened at a worse price than ours, so we came first
          fills = better_or_equal(r.side, r.price, h.price);
      }
      if (fills && fill_resting(now, i, shares)) continue;
      ++i;
    }
  }

  // Returns true if the order is finished and has been removed.
  bool fill_resting(Time now, std::size_t i, std::uint32_t shares) {
    Resting& r = resting_[i];
    const std::uint32_t n = std::min(shares, r.shares);
    r.shares -= n;
    const Fill fill{now, r.id, r.side, n, r.price, true};
    const bool done = r.shares == 0;
    if (done) resting_.erase(resting_.begin() + static_cast<std::ptrdiff_t>(i));
    on_fill(fill);
    if (done) on_done(now, fill.order, 0);
    return done;
  }

  void accept(const Action& a) {
    std::uint32_t left = a.shares;
    // Take what is on offer, best price first, minus what we took before.
    std::vector<Fill> fills;
    levels(other(a.side)).for_each([&](const Level& l) {
      const std::uint32_t price = level_price(other(a.side), l.key);
      if (left == 0 || !better_or_equal(a.side, a.price, price)) return;
      std::uint64_t& taken = taken_[{other(a.side), price}];
      const auto n = static_cast<std::uint32_t>(
          std::min<std::uint64_t>(left, l.shares - std::min(l.shares, taken)));
      if (n == 0) return;
      taken += n;
      left -= n;
      fills.push_back({a.time, a.id, a.side, n, price, false});
    });
    // A resting order that would still cross is refused by our own rules: joining
    // the other side's price would be a locked market.
    const Level* opposite = levels(other(a.side)).best();
    const bool crosses =
        opposite && better_or_equal(a.side, a.price, level_price(other(a.side), opposite->key));
    const bool rests = a.rest && left > 0 && !crosses;
    if (rests) {
      std::uint64_t ahead = 0;
      levels(a.side).for_each([&](const Level& l) {
        if (l.key == level_key(a.side, a.price)) ahead = l.shares;
      });
      resting_.push_back({a.id, ++arrivals_, a.side, left, a.price, ahead});
    }
    for (const Fill& f : fills) on_fill(f);
    if (!rests) on_done(a.time, a.id, left);
  }

  void cancel_now(Time now, std::uint64_t id) {
    const auto it = std::ranges::find(resting_, id, &Resting::id);
    if (it == resting_.end()) return;  // it traded before the cancel got there
    const std::uint32_t left = it->shares;
    resting_.erase(it);
    on_done(now, id, left);
  }

  // As historic shares leave a price, so does our claim to have used them up.
  void taken_forget(Side side, std::uint32_t price, std::uint32_t shares) {
    const auto it = taken_.find({side, price});
    if (it == taken_.end()) return;
    it->second -= std::min<std::uint64_t>(it->second, shares);
    if (it->second == 0) taken_.erase(it);
  }

  std::uint16_t locate_;
  QueueModel model_;
  std::unordered_map<std::uint64_t, Historic> orders_;
  FlatLevels levels_[2];
  std::vector<Resting> resting_;
  std::map<std::pair<Side, std::uint32_t>, std::uint64_t> taken_;
  std::priority_queue<Action, std::vector<Action>, std::greater<>> inbox_;
  std::uint64_t arrivals_ = 0, last_id_ = 0, inbox_order_ = 0;
};

}  // namespace sim
