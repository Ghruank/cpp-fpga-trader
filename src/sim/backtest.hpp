// Runs one strategy over one stock's day.
#pragma once

#include <algorithm>
#include <array>
#include <span>
#include <string>
#include <vector>

#include "itch.hpp"
#include "sim/exchange.hpp"
#include "sim/strategies.hpp"
#include "trading_core.hpp"

namespace sim {

constexpr Time at(unsigned h, unsigned m, unsigned s = 0) {
  return (h * 3600ull + m * 60 + s) * 1'000'000'000;
}

// One stock's messages, cut out of the file once and replayed many times.
struct Tape {
  std::string symbol;
  std::uint16_t locate = 0;
  std::vector<std::byte> bytes;

  static std::vector<Tape> load(std::span<const std::byte> file, const std::vector<std::string>& want) {
    std::vector<Tape> tapes;
    std::vector<int> which(65536, -1);
    for (std::size_t p = 0; file.size() - p >= 2;) {
      const std::size_t len = itch::load_be<std::uint16_t>(&file[p]);
      if (file.size() - p < 2 + len) break;
      const std::byte* m = &file[p + 2];
      const char type = static_cast<char>(m[0]);
      const auto header = itch::Header::decode(m);
      if (type == 'R') {
        const std::string symbol(itch::StockDirectory::decode(m).stock.view());
        if (std::ranges::find(want, symbol) != want.end()) {
          which[header.locate] = static_cast<int>(tapes.size());
          tapes.push_back({symbol, header.locate, {}});
        }
      }
      const auto copy = [&](Tape& t) { t.bytes.insert(t.bytes.end(), &file[p], &file[p] + 2 + len); };
      if (type == 'S') for (Tape& t : tapes) copy(t);
      else if (which[header.locate] >= 0) copy(tapes[static_cast<std::size_t>(which[header.locate])]);
      p += 2 + len;
    }
    // In the order they were asked for.
    std::ranges::sort(tapes, {}, [&](const Tape& t) { return std::ranges::find(want, t.symbol) - want.begin(); });
    return tapes;
  }
};

// The mid price whenever it changed, to judge fills by what happened afterwards.
class MidHistory {
 public:
  void add(Time t, double mid) {
    if (points_.empty() || points_.back().second != mid) points_.push_back({t, mid});
  }
  double at(Time t) const {
    const auto it = std::ranges::upper_bound(points_, t, {}, &std::pair<Time, double>::first);
    return it == points_.begin() ? 0 : std::prev(it)->second;
  }
  double last() const { return points_.empty() ? 0 : points_.back().second; }

 private:
  std::vector<std::pair<Time, double>> points_;
};

struct Result {
  double gross = 0, fees = 0, net = 0;  // dollars
  std::uint64_t shares = 0, fills = 0, orders = 0;
  std::int64_t final_position = 0;
  double hit_rate = 0;               // orders that traded at all
  std::uint64_t entry_shares = 0;
  // How far the mid moved in our favour after we entered, relative to the price
  // we got: in cents per share, before fees. Index 0 is right away.
  std::array<double, 4> markout{};
  static constexpr std::array<Time, 4> kHorizons{0, 100'000'000, 1'000'000'000, 10'000'000'000};

  Result& operator+=(const Result& o) {
    const double a = static_cast<double>(entry_shares), b = static_cast<double>(o.entry_shares);
    for (std::size_t i = 0; i < markout.size(); ++i)
      markout[i] = a + b > 0 ? (markout[i] * a + o.markout[i] * b) / (a + b) : 0;
    const double oa = static_cast<double>(orders), ob = static_cast<double>(o.orders);
    hit_rate = oa + ob > 0 ? (hit_rate * oa + o.hit_rate * ob) / (oa + ob) : 0;
    gross += o.gross; fees += o.fees; net += o.net;
    shares += o.shares; entry_shares += o.entry_shares; fills += o.fills; orders += o.orders;
    final_position += o.final_position;
    return *this;
  }
};

// Feeds a tape through the exchange simulator and calls `on_quote(time, quote,
// market open)` after every change to the book, as the strategy would see it.
template <class F>
class Driver {
 public:
  Driver(const Tape& tape, Exchange& exchange, Time from, Time until, F on_quote)
      : tape_(tape), exchange_(exchange), from_(from), until_(until), on_quote_(on_quote) {}

  void run() { itch::parse(tape_.bytes, *this); }

  void operator()(const itch::SystemEvent& m) {
    if (m.event == 'Q') session_ = true;
    if (m.event == 'M') session_ = false;
  }
  void operator()(const itch::TradingAction& m) {
    if (m.header.locate == tape_.locate) trading_ = m.state == 'T';
  }
  template <class M>
    requires std::invocable<Exchange&, const M&>
  void operator()(const M& m) {
    const Time now = m.header.timestamp;
    if (now > until_) return;
    exchange_(m);
    if (now < from_) return;
    const Quote q = exchange_.quote();
    on_quote_(now, q, session_ && trading_);
  }

 private:
  const Tape& tape_;
  Exchange& exchange_;
  Time from_, until_;
  F on_quote_;
  bool session_ = false, trading_ = false;
};

template <class Strategy>
Result run(const Tape& tape, const typename Strategy::Config& config, Time from, Time until,
           QueueModel model = QueueModel::Exact, Costs costs = {}) {
  Exchange exchange(tape.locate, model);
  Ledger ledger(costs);
  Strategy strategy(config, exchange, ledger);
  strategy.close_at(until);
  MidHistory mids;
  // Half a minute of extra time, to close positions and to judge the last fills.
  Driver driver(tape, exchange, from, until + 30'000'000'000, [&](Time now, const Quote& q, bool open) {
    if (q.bid_price && q.ask_price > q.bid_price) mids.add(now, mid_of(q));
    strategy.on_quote(now, q, open);
  });
  driver.run();

  Result r;
  r.gross = ledger.gross(mids.last());
  r.fees = ledger.fees();
  r.net = r.gross - r.fees;
  r.shares = ledger.shares();
  r.fills = ledger.fills().size();
  r.final_position = ledger.position();
  if constexpr (requires { strategy.hit_rate(); }) {
    r.hit_rate = strategy.hit_rate();
    r.orders = strategy.orders();
  }
  for (const Fill& f : strategy.entries()) {
    r.entry_shares += f.shares;
    for (std::size_t h = 0; h < r.markout.size(); ++h) {
      const double move = mids.at(f.time + Result::kHorizons[h]) - f.price / 1e4;
      r.markout[h] += 100 * f.shares * (f.side == Side::Buy ? move : -move);
    }
  }
  for (double& m : r.markout) m = r.entry_shares ? m / static_cast<double>(r.entry_shares) : 0;
  return r;
}

}  // namespace sim
