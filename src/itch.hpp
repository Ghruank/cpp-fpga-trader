// Nasdaq TotalView-ITCH 5.0 decoding.
//
// A sample file is a sequence of [2-byte big-endian length][message]. Messages
// are fixed-layout and big-endian; prices are integers in units of $0.0001 and
// timestamps are nanoseconds since midnight, US Eastern time.
#pragma once

#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>

namespace itch {

template <std::unsigned_integral T>
inline T load_be(const std::byte* p) {
  T v;
  std::memcpy(&v, p, sizeof v);  // compiles to a single unaligned load
  if constexpr (std::endian::native == std::endian::little) v = std::byteswap(v);
  return v;
}

inline std::uint64_t load_be48(const std::byte* p) {
  return (std::uint64_t{load_be<std::uint16_t>(p)} << 32) | load_be<std::uint32_t>(p + 2);
}

enum class Side : std::uint8_t { Buy = 0, Sell = 1 };

// Fields common to every message. `locate` is a small integer that identifies
// the stock for the day, so a book can be found by array index, not by name.
struct Header {
  std::uint16_t locate;
  std::uint64_t timestamp;

  static Header decode(const std::byte* p) {
    return {load_be<std::uint16_t>(p + 1), load_be48(p + 5)};
  }
};

struct Symbol {
  char text[8];  // padded on the right with spaces

  static Symbol decode(const std::byte* p) {
    Symbol s;
    std::memcpy(s.text, p, sizeof s.text);
    return s;
  }
  std::string_view view() const {
    std::string_view v(text, sizeof text);
    return v.substr(0, v.find_last_not_of(' ') + 1);
  }
};

struct SystemEvent {
  Header header;
  char event;  // O/C messages start/end, S/E system hours, Q/M market hours

  static SystemEvent decode(const std::byte* p) {
    return {Header::decode(p), static_cast<char>(p[11])};
  }
};

struct StockDirectory {
  Header header;
  Symbol stock;

  static StockDirectory decode(const std::byte* p) {
    return {Header::decode(p), Symbol::decode(p + 11)};
  }
};

struct TradingAction {
  Header header;
  Symbol stock;
  char state;  // T trading, H halted, P paused, Q quotation only

  static TradingAction decode(const std::byte* p) {
    return {Header::decode(p), Symbol::decode(p + 11), static_cast<char>(p[19])};
  }
};

struct AddOrder {
  Header header;
  std::uint64_t ref;
  Side side;
  std::uint32_t shares;
  std::uint32_t price;

  static AddOrder decode(const std::byte* p) {
    return {Header::decode(p), load_be<std::uint64_t>(p + 11),
            static_cast<char>(p[19]) == 'B' ? Side::Buy : Side::Sell,
            load_be<std::uint32_t>(p + 20), load_be<std::uint32_t>(p + 32)};
  }
};

// A resting order traded, at its own price or (type C) at a different one.
struct OrderExecuted {
  Header header;
  std::uint64_t ref;
  std::uint32_t shares;

  static OrderExecuted decode(const std::byte* p) {
    return {Header::decode(p), load_be<std::uint64_t>(p + 11), load_be<std::uint32_t>(p + 19)};
  }
};

// Part of an order was cancelled; the rest keeps its place in the queue.
struct OrderCancel {
  Header header;
  std::uint64_t ref;
  std::uint32_t shares;

  static OrderCancel decode(const std::byte* p) {
    return {Header::decode(p), load_be<std::uint64_t>(p + 11), load_be<std::uint32_t>(p + 19)};
  }
};

struct OrderDelete {
  Header header;
  std::uint64_t ref;

  static OrderDelete decode(const std::byte* p) {
    return {Header::decode(p), load_be<std::uint64_t>(p + 11)};
  }
};

// The old order is gone and a new one takes over its stock and side. It goes to
// the back of the queue at its price.
struct OrderReplace {
  Header header;
  std::uint64_t old_ref;
  std::uint64_t new_ref;
  std::uint32_t shares;
  std::uint32_t price;

  static OrderReplace decode(const std::byte* p) {
    return {Header::decode(p), load_be<std::uint64_t>(p + 11), load_be<std::uint64_t>(p + 19),
            load_be<std::uint32_t>(p + 27), load_be<std::uint32_t>(p + 31)};
  }
};

// A trade against a hidden order. It never touches the visible book.
struct HiddenTrade {
  Header header;
  std::uint32_t shares;
  std::uint32_t price;

  static HiddenTrade decode(const std::byte* p) {
    return {Header::decode(p), load_be<std::uint32_t>(p + 20), load_be<std::uint32_t>(p + 32)};
  }
};

struct ParseStats {
  std::uint64_t messages = 0;
  std::uint64_t malformed = 0;  // unknown type, or wrong length for its type
  std::size_t consumed = 0;     // bytes; a message cut off at the end is left over
};

namespace detail {

// Messages the handler has no overload for are never decoded.
template <class M, class H>
inline bool emit(const std::byte* p, std::size_t len, std::size_t expected, H& h) {
  if (len != expected) [[unlikely]] return false;
  if constexpr (std::invocable<H&, const M&>) h(M::decode(p));
  return true;
}

template <class H>
inline bool dispatch(const std::byte* p, std::size_t len, H& h) {
  if (len == 0) [[unlikely]] return false;
  switch (static_cast<char>(p[0])) {
    case 'A': return emit<AddOrder>(p, len, 36, h);
    case 'F': return emit<AddOrder>(p, len, 40, h);  // same, plus the market maker's ID
    case 'E': return emit<OrderExecuted>(p, len, 31, h);
    case 'C': return emit<OrderExecuted>(p, len, 36, h);
    case 'X': return emit<OrderCancel>(p, len, 23, h);
    case 'D': return emit<OrderDelete>(p, len, 19, h);
    case 'U': return emit<OrderReplace>(p, len, 35, h);
    case 'P': return emit<HiddenTrade>(p, len, 44, h);
    case 'S': return emit<SystemEvent>(p, len, 12, h);
    case 'R': return emit<StockDirectory>(p, len, 39, h);
    case 'H': return emit<TradingAction>(p, len, 25, h);
    // Valid messages that nothing here uses yet.
    case 'Y': return len == 20;  // short sale restriction
    case 'L': return len == 26;  // market maker status
    case 'V': return len == 35;  // market-wide circuit breaker levels
    case 'W': return len == 12;  // market-wide circuit breaker hit
    case 'K': return len == 28;  // IPO quoting period
    case 'J': return len == 35;  // auction collar
    case 'h': return len == 21;  // operational halt
    case 'Q': return len == 40;  // opening/closing cross
    case 'B': return len == 19;  // broken trade
    case 'I': return len == 50;  // auction imbalance
    case 'N': return len == 20;  // retail interest
    case 'O': return len == 48;  // direct listing price discovery
    default: return false;
  }
}

}  // namespace detail

// Calls `h(message)` for every message type `h` accepts.
template <class H>
ParseStats parse(std::span<const std::byte> buf, H&& h,
                 std::uint64_t max_messages = UINT64_MAX) {
  ParseStats stats;
  const std::byte* p = buf.data();
  const std::byte* const end = p + buf.size();
  while (end - p >= 2 && stats.messages < max_messages) {
    const std::size_t len = load_be<std::uint16_t>(p);
    if (static_cast<std::size_t>(end - p) < 2 + len) break;
    if (!detail::dispatch(p + 2, len, h)) [[unlikely]] ++stats.malformed;
    ++stats.messages;
    p += 2 + len;
  }
  stats.consumed = static_cast<std::size_t>(p - buf.data());
  return stats;
}

}  // namespace itch
