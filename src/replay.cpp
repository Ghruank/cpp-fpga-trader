// Replays a file and prints one stock's book at a chosen time.
//
//   replay FILE SYMBOL [HH:MM:SS] [levels]
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "book_builder.hpp"
#include "itch.hpp"
#include "mapped_file.hpp"

struct Replay {
  std::string symbol;
  std::uint64_t stop_at;
  BookBuilder<> book{1 << 21};
  int locate = -1;
  std::uint64_t updates = 0, last = 0;

  void operator()(const itch::StockDirectory& m) {
    if (m.stock.view() == symbol) locate = m.header.locate;
  }
  template <class M>
    requires std::invocable<BookBuilder<>&, const M&>
  void operator()(const M& m) {
    if (m.header.timestamp > stop_at) return;
    book(m);
    last = m.header.timestamp;
    updates += m.header.locate == locate;
  }
};

int main(int argc, char** argv) {
  unsigned h = 24, m = 0, s = 0;
  if (argc < 3 || (argc > 3 && std::sscanf(argv[3], "%u:%u:%u", &h, &m, &s) != 3)) {
    std::fprintf(stderr, "usage: %s FILE SYMBOL [HH:MM:SS] [levels]\n", argv[0]);
    return 2;
  }
  const std::size_t depth = argc > 4 ? std::strtoul(argv[4], nullptr, 10) : 8;
  const MappedFile file(argv[1]);
  Replay replay{argv[2], (h * 3600ull + m * 60 + s) * 1'000'000'000};
  itch::parse(file.bytes(), replay);
  if (replay.locate < 0) {
    std::fprintf(stderr, "no such symbol: %s\n", argv[2]);
    return 1;
  }

  const auto locate = static_cast<std::uint16_t>(replay.locate);
  std::vector<Level> side[2];
  for (const itch::Side sd : {itch::Side::Buy, itch::Side::Sell})
    replay.book.levels(locate, sd).for_each([&](Level l) {
      l.key = level_price(sd, l.key);
      side[static_cast<int>(sd)].push_back(l);
    });
  const auto secs = replay.last / 1'000'000'000;
  std::printf("%s at %02llu:%02llu:%02llu, %llu updates, %zu bid and %zu ask levels\n\n",
              argv[2], static_cast<unsigned long long>(secs / 3600),
              static_cast<unsigned long long>(secs / 60 % 60),
              static_cast<unsigned long long>(secs % 60),
              static_cast<unsigned long long>(replay.updates), side[0].size(), side[1].size());
  std::printf("%7s %10s %11s | %-11s %-10s %s\n", "orders", "shares", "bid", "ask", "shares", "orders");
  for (std::size_t i = 0; i < depth && (i < side[0].size() || i < side[1].size()); ++i) {
    if (i < side[0].size())
      std::printf("%7u %10llu %11.4f | ", side[0][i].orders,
                  static_cast<unsigned long long>(side[0][i].shares), side[0][i].key / 1e4);
    else
      std::printf("%30s | ", "");
    if (i < side[1].size())
      std::printf("%-11.4f %-10llu %u", side[1][i].key / 1e4,
                  static_cast<unsigned long long>(side[1][i].shares), side[1][i].orders);
    std::printf("\n");
  }
}
