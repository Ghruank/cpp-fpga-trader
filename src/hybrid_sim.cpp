// The whole system in one simulation: a simulated exchange, the FPGA making the
// fast decisions clock cycle by clock cycle, and software supervising it.
//
//   exchange --feed--> FPGA --orders--> exchange
//      |                ^
//      +--> software ---+  settings, position corrections, the off switch
//
// Software is slow on purpose: it wakes up every 100 microseconds of market time,
// which is the kind of job it should have. It widens the FPGA's demands when the
// market is volatile, reports orders that did not trade, moves the price window
// when the market drifts, and switches trading off when a loss limit is hit.
//
//   hybrid_sim FILE --symbol INTC [--from HH:MM:SS] [--until HH:MM:SS]
//              [--wire-ns 500] [--loss-limit 200]
#include <cmath>
#include <cstdio>
#include <deque>

#include "args.hpp"
#include "fpga/fpga_sim.hpp"
#include "histogram.hpp"
#include "mapped_file.hpp"
#include "net/packetizer.hpp"
#include "sim/backtest.hpp"

namespace {

using namespace sim;

unsigned long long u(std::uint64_t v) { return v; }

struct Settings {
  std::string symbol;
  Time from, until, wire;
  double loss_limit;
  Time hold;
  TriggerConfig trigger;
};

class Hybrid {
 public:
  Hybrid(const Tape& tape, const Settings& settings)
      : tape_(tape), s_(settings), exchange_(tape.locate, QueueModel::Exact), ledger_(Costs{}) {
    fpga_.on_order = [this](const FpgaSim::OrderEvent& e) {
      const auto order = e.order();
      const Time left = time_of(e.cycle);
      const auto id = exchange_.send(left + s_.wire, order.side, order.shares, order.price, false);
      fpga_orders_[id] = order.side;
      ++sent_;
      reaction_.record(left - packet_time_);
    };
    exchange_.on_fill = [this](const Fill& f) {
      ledger_.fill(f);
      if (fpga_orders_.contains(f.order)) exits_.push_back({f.time + s_.hold, f.side, f.shares});
    };
    exchange_.on_done = [this](Time, std::uint64_t id, std::uint32_t left) {
      if (const auto it = fpga_orders_.find(id); it != fpga_orders_.end()) {
        hits_ += left < s_.trigger.order_shares;
        // The FPGA assumed a full fill, so software owes it a correction.
        correction_ += it->second == Side::Buy ? -std::int64_t{left} : std::int64_t{left};
        fpga_orders_.erase(it);
      } else if (id == exit_id_) {
        const std::uint32_t closed = exit_.shares - left;
        correction_ += exit_.side == Side::Buy ? -std::int64_t{closed} : std::int64_t{closed};
        if (left) exits_.push_front({0, exit_.side, left});
        exit_id_ = 0;
      }
    };
  }

  int run() {
    // Find a price to centre the window on, as software would before the open.
    {
      Exchange look(tape_.locate, QueueModel::Exact);
      bool found = false;
      Driver driver(tape_, look, s_.from, s_.until, [&](Time, const Quote& q, bool) {
        if (!found && q.bid_price) { window_ = Window::around(q.bid_price); found = true; }
      });
      driver.run();
      if (!found) throw std::runtime_error("no quotes in that period");
    }
    apply(false);

    Packetizer packets(tape_.bytes);
    std::vector<std::byte> packet;
    Time now = 0;
    while (packets.peek(now) && now < s_.until + 30'000'000'000) {
      wait_until(now);
      // Software has nothing to do until a minute before trading starts.
      if (now + 60'000'000'000 < s_.from) next_wakeup_ = now;
      while (next_wakeup_ <= now) { software(next_wakeup_); next_wakeup_ += kWakeup; }
      packets.next(packet);
      packet_time_ = now;
      fpga_.send(packet);
      itch::parse(std::span(packet).subspan(mold::kHeaderSize), *this);
      if (fpga_.stale()) {
        std::printf("the FPGA stopped itself: %s\n", FpgaSim::describe(fpga_.errors()).c_str());
        return 1;
      }
    }
    report();
    // Once nothing is in flight, both sides must agree on the position.
    software(now);
    fpga_.idle(10);
    const bool agree = fpga_.position() == ledger_.position();
    std::printf("position: FPGA %lld, exchange %lld: %s\n", static_cast<long long>(fpga_.position()),
                static_cast<long long>(ledger_.position()), agree ? "agree" : "DISAGREE");
    return agree ? 0 : 1;
  }

  // The exchange and software see the same messages.
  void operator()(const itch::SystemEvent&) {}
  template <class M>
    requires std::invocable<Exchange&, const M&>
  void operator()(const M& m) {
    updates_ += m.header.locate == tape_.locate;
    exchange_(m);
  }

 private:
  static constexpr Time kWakeup = 100'000;
  struct Exit { Time due; Side side; std::uint32_t shares; };

  // Market time and FPGA cycles: idle time is skipped, so the mapping moves.
  Time time_of(std::uint64_t cycle) const {
    return base_time_ + static_cast<Time>(static_cast<double>(cycle - base_cycle_) * 1000 / FpgaSim::kClockMhz);
  }
  void wait_until(Time t) {
    if (base_time_) {
      const Time here = time_of(fpga_.cycle());
      if (t > here)
        fpga_.settle(static_cast<std::uint64_t>(static_cast<double>(t - here) * FpgaSim::kClockMhz / 1000),
                     updates_);
      // The FPGA is still busy with the previous packet: this one waits its turn.
      t = std::max(t, time_of(fpga_.cycle()));
    }
    base_time_ = t;
    base_cycle_ = fpga_.cycle();
  }

  void software(Time now) {
    const Quote q = exchange_.quote();
    if (!q.bid_price || q.ask_price <= q.bid_price) return;
    const double mid = mid_of(q);
    last_mid_ = mid;

    // Volatility: a running average of the size of price changes, in cents.
    if (previous_mid_ > 0) volatility_ += 0.001 * (100 * std::abs(mid - previous_mid_) - volatility_);
    previous_mid_ = mid;

    if (correction_) {
      fpga_.adjust_position(static_cast<std::int32_t>(correction_));
      correction_ = 0;
      ++corrections_;
    }
    if (exit_id_ == 0 && !exits_.empty() && (exits_.front().due <= now || now >= s_.until)) {
      exit_ = exits_.front();
      exits_.pop_front();
      const bool selling = exit_.side == Side::Buy;
      exit_id_ = exchange_.send(now + kSoftwareLatency, selling ? Side::Sell : Side::Buy, exit_.shares,
                                selling ? q.bid_price - 200 : q.ask_price + 200, false);
    }

    const bool lost_too_much = ledger_.net(mid) < -s_.loss_limit;
    if (lost_too_much && !halted_) {
      halted_ = true;
      std::printf("loss limit reached at %02llu:%02llu:%02llu: software switched the FPGA off\n",
                  u(now / 3'600'000'000'000), u(now / 60'000'000'000 % 60), u(now / 1'000'000'000 % 60));
    }
    const bool on = !halted_ && now >= s_.from && now < s_.until;
    // Ask for a clearer signal when prices jump around more.
    const int ratio = std::clamp(static_cast<int>(s_.trigger.ratio * (1 + 20 * volatility_)), 1, 255);
    if (on != on_ || std::abs(ratio - ratio_) > std::max(1, ratio_ / 4)) {
      ratio_ = ratio;
      apply(on);
    }
    const double drift = std::abs(mid * 1e4 - (window_.base + 204'800.0));
    if (drift > 150'000 && !warned_) {
      warned_ = true;  // moving the window needs a rebuilt book, so trading pauses
      halted_ = true;
      std::puts("price drifted to the edge of the FPGA's window: software switched it off");
    }
  }

  void apply(bool on) {
    TriggerConfig c = s_.trigger;
    c.enabled = on;
    if (ratio_) c.ratio = static_cast<std::uint8_t>(ratio_);
    fpga_.configure(c, tape_.locate, window_, tape_.symbol);
    on_ = on;
    ++reconfigured_;
  }

  void report() {
    std::printf("%s: FPGA sent %llu orders, %.1f%% found shares; software made %llu position corrections "
                "and %llu setting changes\n", tape_.symbol.c_str(), u(sent_),
                sent_ ? 100.0 * static_cast<double>(hits_) / static_cast<double>(sent_) : 0.0, u(corrections_),
                u(reconfigured_));
    std::printf("packet starts arriving -> order leaves, ns: p50 %llu  p99 %llu  max %llu\n",
                u(reaction_.quantile(.5)), u(reaction_.quantile(.99)), u(reaction_.max()));
    std::printf("gross $%.2f, fees $%.2f, net $%.2f on %llu shares\n", ledger_.gross(last_mid_),
                ledger_.fees(), ledger_.net(last_mid_), u(ledger_.shares()));
  }

  static constexpr Time kSoftwareLatency = 5'000;
  const Tape& tape_;
  Settings s_;
  Exchange exchange_;
  Ledger ledger_;
  FpgaSim fpga_;
  Window window_{};
  Time base_time_ = 0, packet_time_ = 0, next_wakeup_ = 0;
  std::uint64_t base_cycle_ = 0;
  std::unordered_map<std::uint64_t, Side> fpga_orders_;
  std::deque<Exit> exits_;
  Exit exit_{};
  std::uint64_t exit_id_ = 0;
  std::int64_t correction_ = 0;
  double volatility_ = 0, previous_mid_ = 0, last_mid_ = 0;
  int ratio_ = 0;
  bool on_ = false, halted_ = false, warned_ = false;
  std::uint64_t updates_ = 0, sent_ = 0, hits_ = 0, corrections_ = 0, reconfigured_ = 0;
  Histogram reaction_;
};

int run(Args args) {
  if (args.positional.size() != 1) throw std::invalid_argument("need one FILE");
  Settings s;
  s.symbol = args.str("symbol", "INTC");
  s.from = args.time("from", at(9, 35));
  s.until = args.time("until", at(12, 55));
  s.wire = static_cast<Time>(args.num("wire-ns", 500));
  s.loss_limit = args.num("loss-limit", 200);
  s.hold = static_cast<Time>(args.num("hold-ms", 1000) * 1e6);
  s.trigger.enabled = true;
  s.trigger.ratio = static_cast<std::uint8_t>(args.num("ratio", 4));
  s.trigger.max_position = static_cast<std::uint32_t>(args.num("max-position", 500));
  args.done();
  const MappedFile file(args.positional[0].c_str());
  const auto tapes = Tape::load(file.bytes(), {s.symbol});
  if (tapes.empty()) throw std::invalid_argument("no such symbol: " + s.symbol);
  return Hybrid(tapes[0], s).run();
}

}  // namespace

int main(int argc, char** argv) try {
  return run(Args(argc, argv));
} catch (const std::exception& e) {
  std::fprintf(stderr, "hybrid_sim: %s\n", e.what());
  return 2;
}
