// Runs the FPGA design (rtl/) one clock cycle at a time, as compiled to C++ by
// Verilator, and gives it an interface like a network card's.
#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "Vtrader_top.h"
#include "ouch.hpp"
#include "trigger.hpp"

// The FPGA's view of prices: 4096 one-cent steps starting at `base`.
struct Window {
  std::uint32_t base = 0;  // in $0.0001
  static constexpr std::uint32_t kSteps = 4096;

  bool contains(std::uint32_t price) const {
    return price >= base && (price - base) % 100 == 0 && (price - base) / 100 < kSteps;
  }
  // Centred on a price, but never below zero.
  static Window around(std::uint32_t price) {
    const std::uint32_t half = kSteps / 2 * 100, whole = price / 100 * 100;
    return {whole > half ? whole - half : 0};
  }
};

class FpgaSim {
 public:
  static constexpr double kClockMhz = 156.25;  // 64 bits per cycle is then 10 Gb/s

  struct QuoteEvent {
    std::uint64_t cycle, sequence;
    Quote quote;
  };
  struct OrderEvent {
    std::uint64_t cycle;  // when its first eight bytes left
    std::vector<std::byte> frame;
    ouch::EnterOrder order() const { return ouch::EnterOrder::decode(&frame.at(kFrameHeader)); }
  };
  static constexpr std::size_t kFrameHeader = 14 + 20 + 8;

  std::function<void(const QuoteEvent&)> on_quote = [](const QuoteEvent&) {};
  std::function<void(const OrderEvent&)> on_order = [](const OrderEvent&) {};

  FpgaSim() { reset(); }
  ~FpgaSim() { top_.final(); }

  void reset() {
    top_.rx_valid = top_.cfg_we = 0;
    top_.rst = 1;
    for (int i = 0; i < 4; ++i) step();
    top_.rst = 0;
    for (int i = 0; !top_.ready; ++i) {
      if (i > 100'000) throw std::runtime_error("the FPGA never became ready");
      step();
    }
  }

  void configure(const TriggerConfig& c, std::uint16_t locate, Window window,
                 const std::string& symbol) {
    window_ = window;
    const auto step_of = [&](std::uint32_t price, bool up) -> std::uint32_t {
      if (price <= window.base) return 0;
      const std::uint32_t s = (price - window.base + (up ? 99 : 0)) / 100;
      return std::min(s, Window::kSteps - 1);
    };
    std::string padded = symbol;
    padded.resize(8, ' ');
    write(0, 0);  // off while the settings are half changed
    write(1, locate);
    write(2, window.base);
    write(3, c.ratio);
    write(4, c.max_spread / 100);
    write(5, c.order_shares);
    write(6, step_of(c.min_price, true));
    write(7, step_of(c.max_price, false));
    write(8, c.max_position);
    write(9, itch::load_be<std::uint32_t>(reinterpret_cast<const std::byte*>(padded.data())));
    write(10, itch::load_be<std::uint32_t>(reinterpret_cast<const std::byte*>(padded.data()) + 4));
    write(0, c.enabled);
  }
  void adjust_position(std::int32_t delta) { write(11, static_cast<std::uint32_t>(delta)); }

  // Sends one UDP payload in an Ethernet frame. Returns the cycle in which its
  // first eight bytes went in; byte `i` of the payload goes in at
  // `result + (kFrameHeader + i) / 8`.
  static std::uint64_t cycles_to_send(std::size_t payload) {
    return (std::max<std::size_t>(60, kFrameHeader + payload) + 7) / 8;
  }
  std::uint64_t send(std::span<const std::byte> payload, std::uint16_t port = 26400) {
    frame_.assign(std::max<std::size_t>(60, kFrameHeader + payload.size()), std::byte{0});
    std::byte* p = frame_.data();
    const auto ip_length = static_cast<std::uint16_t>(28 + payload.size());
    mold::store_be(p + 12, std::uint16_t{0x0800});
    p[14] = std::byte{0x45};
    mold::store_be(p + 16, ip_length);
    p[22] = std::byte{64};
    p[23] = std::byte{17};
    mold::store_be(p + 36, port);
    mold::store_be(p + 38, static_cast<std::uint16_t>(ip_length - 20));
    std::memcpy(p + kFrameHeader, payload.data(), payload.size());
    return send_raw(frame_);
  }

  std::uint64_t send_raw(std::span<const std::byte> frame) {
    const std::uint64_t first = cycle_;
    for (std::size_t at = 0; at < frame.size(); at += 8) {
      const std::size_t n = std::min<std::size_t>(8, frame.size() - at);
      std::uint64_t data = 0;
      std::memcpy(&data, &frame[at], n);
      top_.rx_data = data;
      top_.rx_keep = static_cast<std::uint8_t>((1u << n) - 1);
      top_.rx_last = at + 8 >= frame.size();
      top_.rx_valid = 1;
      step();
    }
    top_.rx_valid = 0;
    return first;
  }

  // Waits, but no longer than it takes for `settled()` to become true.
  template <class F>
  void idle(std::uint64_t cycles, F&& settled) {
    while (cycles-- > 0 && !settled()) step();
  }
  void idle(std::uint64_t cycles) { idle(cycles, [] { return false; }); }
  // Waits until there is nothing left to do: every book update that went in, since
  // the start, has produced its quote, and any order it caused has left. An order
  // starts five cycles after its quote.
  void settle(std::uint64_t max_cycles, std::uint64_t updates_sent) {
    idle(max_cycles, [&] { return quotes_ >= updates_sent && cycle_ >= last_activity_ + 10; });
  }

  std::uint64_t cycle() const { return cycle_; }
  bool stale() const { return top_.stale; }
  unsigned errors() const { return top_.errors; }
  unsigned queue_peak() const { return top_.queue_peak; }  // beyond the 16 in front
  bool market_open() const { return top_.market_open; }
  std::int64_t position() const {
    return static_cast<std::int64_t>(top_.position << 31) >> 31;  // 33-bit signed
  }

  static std::string describe(unsigned errors) {
    static constexpr const char* kNames[] = {"gap in the feed", "malformed packet", "field too big",
                                             "queue overflow", "order table full",
                                             "unknown order", "send queue overflow"};
    std::string s;
    for (unsigned i = 0; i < 7; ++i)
      if (errors >> i & 1) s += (s.empty() ? "" : ", ") + std::string(kNames[i]);
    return s.empty() ? "none" : s;
  }

 private:
  void write(std::uint8_t address, std::uint32_t data) {
    top_.cfg_we = 1;
    top_.cfg_addr = address;
    top_.cfg_data = data;
    step();
    top_.cfg_we = 0;
  }

  void step() {
    top_.clk = 0;
    top_.eval();
    // Outputs are read just before the clock edge, as the next chip would.
    if (top_.quote_valid || top_.tx_valid) last_activity_ = cycle_;
    if (top_.quote_valid) {
      ++quotes_;
      const auto& q = top_.quote;  // packed: ask in the low 45 bits, then bid
      const auto bits = [&](unsigned at, unsigned n) {
        std::uint64_t v = 0;
        for (unsigned i = 0; i < n; ++i) v |= std::uint64_t{(q[(at + i) / 32] >> ((at + i) % 32)) & 1} << i;
        return static_cast<std::uint32_t>(v);
      };
      Quote out;
      if (bits(44, 1)) {
        out.ask_shares = bits(0, 32);
        out.ask_price = window_.base + bits(32, 12) * 100;
      }
      if (bits(89, 1)) {
        out.bid_shares = bits(45, 32);
        out.bid_price = window_.base + bits(77, 12) * 100;
      }
      on_quote({cycle_, top_.quote_seq, out});
    }
    if (top_.tx_valid) {
      if (sending_.frame.empty()) sending_.cycle = cycle_;
      const std::uint64_t data = top_.tx_data;
      for (unsigned i = 0; i < 8; ++i)
        if (top_.tx_keep >> i & 1) sending_.frame.push_back(static_cast<std::byte>(data >> (8 * i)));
      if (top_.tx_last) {
        on_order(sending_);
        sending_.frame.clear();
      }
    }
    top_.clk = 1;
    top_.eval();
    ++cycle_;
  }

  Vtrader_top top_;
  Window window_;
  std::uint64_t cycle_ = 0, last_activity_ = 0, quotes_ = 0;
  OrderEvent sending_{};
  std::vector<std::byte> frame_;
};
