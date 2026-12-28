// The one order message we send: "Enter Order" from Nasdaq's OUCH 5.0.
//
// Real OUCH runs over a TCP session with logins and sequence numbers. Here each
// order travels in its own UDP packet, which keeps the C++ and FPGA paths equal.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "itch.hpp"
#include "net/mold.hpp"

namespace ouch {

inline constexpr std::size_t kEnterOrderSize = 47;

struct EnterOrder {
  std::uint32_t user_ref;  // must increase with every order
  itch::Side side;
  std::uint32_t shares;
  itch::Symbol symbol;
  std::uint32_t price;
  std::uint64_t cause;  // feed sequence number of the message we reacted to

  bool operator==(const EnterOrder& o) const {
    return user_ref == o.user_ref && side == o.side && shares == o.shares && price == o.price &&
           cause == o.cause && std::memcmp(symbol.text, o.symbol.text, 8) == 0;
  }

  // Immediate-or-cancel: it trades on arrival or not at all, and never rests.
  void encode(std::byte* p) const {
    std::memcpy(p, "O....S....SYMBOL  ........3YPNN              ..", kEnterOrderSize);
    mold::store_be(p + 1, user_ref);
    p[5] = static_cast<std::byte>(side == itch::Side::Buy ? 'B' : 'S');
    mold::store_be(p + 6, shares);
    std::memcpy(p + 10, symbol.text, 8);
    mold::store_be(p + 18, std::uint64_t{price});
    // The client order ID is ours to fill in. Naming the message that caused the
    // order lets every order be traced back to a tick, and timed against it.
    for (int i = 0; i < 14; ++i)
      p[31 + i] = static_cast<std::byte>("0123456789ABCDEF"[(cause >> (4 * (13 - i))) & 15]);
    mold::store_be(p + 45, std::uint16_t{0});  // no optional fields
  }
  static EnterOrder decode(const std::byte* p) {
    std::uint64_t cause = 0;
    for (int i = 0; i < 14; ++i) {
      const char c = static_cast<char>(p[31 + i]);
      cause = cause << 4 | static_cast<std::uint64_t>(c <= '9' ? c - '0' : c - 'A' + 10);
    }
    return {itch::load_be<std::uint32_t>(p + 1),
            static_cast<char>(p[5]) == 'B' ? itch::Side::Buy : itch::Side::Sell,
            itch::load_be<std::uint32_t>(p + 6), itch::Symbol::decode(p + 10),
            static_cast<std::uint32_t>(itch::load_be<std::uint64_t>(p + 18)), cause};
  }
};

}  // namespace ouch
