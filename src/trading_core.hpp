// Everything between "a message arrived" and "send this order": the book, the
// market state and the trigger. The FPGA must make exactly the same decisions.
#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <span>
#include <string>

#include "book_builder.hpp"
#include "itch.hpp"
#include "ouch.hpp"
#include "trigger.hpp"

template <class Levels>
inline Quote quote_of(const Levels& bids, const Levels& asks) {
  const auto clamp = [](std::uint64_t n) {
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(n, UINT32_MAX));
  };
  Quote q;
  if (const Level* b = bids.best()) {
    q.bid_price = level_price(itch::Side::Buy, b->key);
    q.bid_shares = clamp(b->shares);
  }
  if (const Level* a = asks.best()) {
    q.ask_price = level_price(itch::Side::Sell, a->key);
    q.ask_shares = clamp(a->shares);
  }
  return q;
}

class TradingCore {
 public:
  TradingCore(const std::string& symbol, const TriggerConfig& config,
              std::size_t expected_orders = 1 << 20)
      : book_(expected_orders), trigger_(config) {
    symbol_.fill(' ');
    std::copy_n(symbol.begin(), std::min(symbol.size(), symbol_.size()), symbol_.begin());
  }

  // Handles one message and returns the order to send because of it, if any.
  std::optional<ouch::EnterOrder> on_message(std::uint64_t sequence,
                                             std::span<const std::byte> message) {
    book_changed_ = false;
    if (!itch::detail::dispatch(message.data(), message.size(), *this)) [[unlikely]] ++malformed_;
    if (!book_changed_) return std::nullopt;

    const Decision d = trigger_.on_quote(quote(), market_open());
    if (!d.fire) return std::nullopt;
    itch::Symbol symbol;
    std::copy(symbol_.begin(), symbol_.end(), symbol.text);
    return ouch::EnterOrder{++orders_, d.side, trigger_.config().order_shares, symbol, d.price,
                            sequence};
  }

  Quote quote() const {
    if (locate_ < 0) return {};
    const auto locate = static_cast<std::uint16_t>(locate_);
    return quote_of(book_.levels(locate, itch::Side::Buy), book_.levels(locate, itch::Side::Sell));
  }
  bool market_open() const { return in_session_ && stock_state_ == 'T'; }
  int locate() const { return locate_; }
  bool book_changed() const { return book_changed_; }  // by the latest message
  std::uint64_t malformed() const { return malformed_; }
  std::uint32_t orders() const { return orders_; }
  const BookBuilder<>& book() const { return book_; }
  Trigger& trigger() { return trigger_; }

  // Message handlers, called by the decoder.
  void operator()(const itch::StockDirectory& m) {
    if (std::equal(symbol_.begin(), symbol_.end(), m.stock.text)) locate_ = m.header.locate;
  }
  void operator()(const itch::SystemEvent& m) {
    if (m.event == 'Q') in_session_ = true;
    if (m.event == 'M') in_session_ = false;
  }
  void operator()(const itch::TradingAction& m) {
    if (m.header.locate == locate_) stock_state_ = m.state;
  }
  template <class M>
    requires std::invocable<BookBuilder<>&, const M&>
  void operator()(const M& m) {
    book_(m);
    book_changed_ = m.header.locate == locate_;
  }

 private:
  std::array<char, 8> symbol_;
  BookBuilder<> book_;
  Trigger trigger_;
  int locate_ = -1;
  bool in_session_ = false;
  char stock_state_ = ' ';
  bool book_changed_ = false;
  std::uint32_t orders_ = 0;
  std::uint64_t malformed_ = 0;
};
