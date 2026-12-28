// Feeds the same packets to the FPGA and to the C++ engine, and compares every
// quote and every order they produce.
#pragma once

#include <deque>
#include <optional>
#include <string>

#include "fpga/fpga_sim.hpp"
#include "histogram.hpp"
#include "trading_core.hpp"

class FpgaChecker {
 public:
  FpgaChecker(const std::string& symbol, std::uint16_t locate, Window window,
              const TriggerConfig& config)
      : window_(window), trigger_(config), core_(symbol, {}) {
    std::string padded = symbol;
    padded.resize(8, ' ');
    std::memcpy(symbol_.text, padded.data(), 8);
    fpga_.configure(config, locate, window, symbol);
    fpga_.on_quote = [this](const FpgaSim::QuoteEvent& e) { check_quote(e); };
    fpga_.on_order = [this](const FpgaSim::OrderEvent& e) { check_order(e); };
  }

  // `packet` is a MoldUDP64 packet that is next in sequence.
  void send(std::span<const std::byte> packet) {
    const mold::Header h = mold::read_header(packet.data());
    const std::uint64_t start = fpga_.cycle();
    std::size_t at = mold::kHeaderSize;
    // The expectation has to be ready before the FPGA answers, which it may do
    // while the packet is still arriving.
    for (unsigned i = 0; i < h.count; ++i) {
      const std::size_t len = itch::load_be<std::uint16_t>(&packet[at]);
      const std::uint64_t complete = start + (FpgaSim::kFrameHeader + at + 1 + len) / 8;
      expect(h.sequence + i, packet.subspan(at + 2, len), complete);
      at += 2 + len;
    }
    fpga_.send(packet);
  }

  // Time between packets. Once every expected answer is in, the rest of the wait
  // is skipped: nothing in the FPGA happens without input.
  void idle(std::uint64_t cycles) {
    fpga_.idle(3);  // the shortest gap Ethernet allows
    if (cycles > 3) fpga_.idle(cycles - 3, [this] { return quotes_.empty() && orders_.empty(); });
  }

  // Lets everything finish and reports whether anything was missing.
  bool finish() {
    fpga_.idle(2000);
    if (!quotes_.empty()) fail("quotes missing from sequence " + std::to_string(quotes_.front().sequence));
    if (!orders_.empty()) fail("orders missing");
    if (fpga_.stale()) fail("FPGA stopped");
    if (fpga_.position() != trigger_.position()) fail("positions differ");
    return ok();
  }

  bool ok() const { return problem_.empty(); }
  const std::string& problem() const { return problem_; }
  std::uint64_t quotes_checked() const { return quotes_checked_; }
  std::uint64_t orders_checked() const { return orders_checked_; }
  std::uint64_t outside_window() const { return outside_window_; }
  // Cycles from the last byte of a message going in.
  const Histogram& quote_cycles() const { return quote_cycles_; }
  const Histogram& order_cycles() const { return order_cycles_; }
  FpgaSim& fpga() { return fpga_; }

 private:
  struct ExpectedQuote { std::uint64_t sequence, complete; Quote quote; };
  struct ExpectedOrder { std::uint64_t complete; ouch::EnterOrder order; };

  void expect(std::uint64_t sequence, std::span<const std::byte> message, std::uint64_t complete) {
    core_.on_message(sequence, message);
    if (!core_.book_changed()) return;
    const Quote real = core_.quote();
    const Quote q = visible();
    outside_window_ += q != real;
    quotes_.push_back({sequence, complete, q});
    const Decision d = trigger_.on_quote(q, core_.market_open());
    if (d.fire)
      orders_.push_back({complete, {++order_count_, d.side, trigger_.config().order_shares, symbol_,
                                    d.price, sequence}});
  }

  // The best prices the FPGA can represent.
  Quote visible() const {
    const auto locate = static_cast<std::uint16_t>(core_.locate());
    FlatLevels one[2];
    for (const Side s : {Side::Buy, Side::Sell}) {
      const FlatLevels& all = core_.book().levels(locate, s);
      const Level* best = all.best();
      if (!best) continue;
      if (window_.contains(level_price(s, best->key))) {
        one[static_cast<int>(s)].add_order(best->key, static_cast<std::uint32_t>(best->shares));
        continue;
      }
      bool found = false;
      all.for_each([&](const Level& l) {
        if (found || !window_.contains(level_price(s, l.key))) return;
        one[static_cast<int>(s)].add_order(l.key, static_cast<std::uint32_t>(l.shares));
        found = true;
      });
    }
    return quote_of(one[0], one[1]);
  }

  void check_quote(const FpgaSim::QuoteEvent& e) {
    if (!ok()) return;
    if (quotes_.empty()) return fail("unexpected quote for sequence " + std::to_string(e.sequence));
    const ExpectedQuote x = quotes_.front();
    quotes_.pop_front();
    if (x.sequence != e.sequence || !(x.quote == e.quote)) {
      const auto text = [](const Quote& q) {
        return std::to_string(q.bid_shares) + "@" + std::to_string(q.bid_price) + " / " +
               std::to_string(q.ask_shares) + "@" + std::to_string(q.ask_price);
      };
      return fail("sequence " + std::to_string(x.sequence) + ": expected " + text(x.quote) +
                  ", FPGA says " + text(e.quote) + " for sequence " + std::to_string(e.sequence));
    }
    ++quotes_checked_;
    quote_cycles_.record(e.cycle - x.complete);
  }

  void check_order(const FpgaSim::OrderEvent& e) {
    if (!ok()) return;
    if (orders_.empty()) return fail("unexpected order for sequence " + std::to_string(e.order().cause));
    const ExpectedOrder x = orders_.front();
    orders_.pop_front();
    std::array<std::byte, ouch::kEnterOrderSize> bytes;
    x.order.encode(bytes.data());
    if (e.frame.size() != FpgaSim::kFrameHeader + bytes.size() ||
        std::memcmp(&e.frame[FpgaSim::kFrameHeader], bytes.data(), bytes.size()) != 0)
      return fail("order for sequence " + std::to_string(x.order.cause) + " differs");
    ++orders_checked_;
    order_cycles_.record(e.cycle - x.complete);
  }

  void fail(const std::string& what) {
    if (ok()) problem_ = what + " (FPGA errors: " + FpgaSim::describe(fpga_.errors()) + ")";
  }

  using Side = itch::Side;
  Window window_;
  Trigger trigger_;
  TradingCore core_;
  itch::Symbol symbol_;
  FpgaSim fpga_;
  std::deque<ExpectedQuote> quotes_;
  std::deque<ExpectedOrder> orders_;
  std::uint32_t order_count_ = 0;
  std::uint64_t quotes_checked_ = 0, orders_checked_ = 0, outside_window_ = 0;
  Histogram quote_cycles_, order_cycles_;
  std::string problem_;
};
