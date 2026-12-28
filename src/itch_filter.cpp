// Keeps only the messages of chosen stocks, plus the market-wide ones.
//
//   gzip -dc day.gz | itch_filter AAPL,MSFT > out.itch
//
// Nasdaq sends the stock directory before any orders, so one pass is enough.
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "itch.hpp"

int main(int argc, char** argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: %s SYM,SYM,... < in > out\n", argv[0]);
    return 2;
  }
  const std::string wanted = "," + std::string(argv[1]) + ",";
  std::vector<bool> keep(65536);
  keep[0] = true;  // locate 0 means "not about one stock"

  std::vector<std::byte> buf(1 << 20);
  std::size_t have = 0;
  unsigned long long in = 0, out = 0, stocks = 0;
  std::vector<std::byte> pending;
  while (const std::size_t n = std::fread(buf.data() + have, 1, buf.size() - have, stdin)) {
    have += n;
    std::size_t at = 0;
    pending.clear();
    while (have - at >= 2) {
      const std::size_t len = itch::load_be<std::uint16_t>(&buf[at]);
      if (have - at < 2 + len) break;
      const std::byte* m = &buf[at + 2];
      if (len >= 11) {
        const auto header = itch::Header::decode(m);
        if (static_cast<char>(m[0]) == 'R' && len == 39) {
          const auto symbol = itch::StockDirectory::decode(m).stock;
          if (wanted.contains("," + std::string(symbol.view()) + ",")) {
            keep[header.locate] = true;
            ++stocks;
          }
        }
        if (keep[header.locate]) {
          pending.insert(pending.end(), &buf[at], &buf[at] + 2 + len);
          ++out;
        }
      }
      ++in;
      at += 2 + len;
    }
    if (std::fwrite(pending.data(), 1, pending.size(), stdout) != pending.size()) {
      std::perror("write");
      return 1;
    }
    have -= at;
    std::memmove(buf.data(), &buf[at], have);
  }
  std::fprintf(stderr, "read %llu messages, kept %llu for %llu stocks, %zu bytes left over\n",
               in, out, stocks, have);
  return std::fflush(stdout) == 0 ? 0 : 1;
}
