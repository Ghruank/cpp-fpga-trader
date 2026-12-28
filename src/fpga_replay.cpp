// Runs real market data through the simulated FPGA and checks it, message by
// message, against the C++ engine.
//
//   fpga_replay FILE --symbol INTC [--ratio 4] [--max-messages N]
#include <algorithm>
#include <chrono>
#include <cstdio>

#include "args.hpp"
#include "fpga/checker.hpp"
#include "mapped_file.hpp"
#include "net/packetizer.hpp"

namespace {

unsigned long long u(std::uint64_t v) { return v; }

struct Finder {  // learns the stock's number and a sensible price window
  std::string symbol;
  int locate = -1;
  bool open = false;
  std::uint32_t price = 0;
  BookBuilder<> book{1 << 20};
  void operator()(const itch::StockDirectory& m) { if (m.stock.view() == symbol) locate = m.header.locate; }
  void operator()(const itch::SystemEvent& m) { open |= m.event == 'Q'; }
  template <class M>
    requires std::invocable<BookBuilder<>&, const M&>
  void operator()(const M& m) {
    if (m.header.locate != locate || price) return;
    book(m);
    if (!open) return;
    const auto l = static_cast<std::uint16_t>(locate);
    const Quote q = quote_of(book.levels(l, itch::Side::Buy), book.levels(l, itch::Side::Sell));
    if (q.bid_price && q.ask_price) price = q.bid_price;
  }
};

int run(Args args) {
  if (args.positional.size() != 1) throw std::invalid_argument("need one FILE");
  const std::string symbol = args.str("symbol", "INTC");
  TriggerConfig config;
  config.enabled = true;
  config.ratio = static_cast<std::uint8_t>(args.num("ratio", 4));
  config.max_position = static_cast<std::uint32_t>(args.num("max-position", 1000));
  const auto limit = static_cast<std::uint64_t>(args.num("max-messages", 1e18));
  args.done();

  const MappedFile file(args.positional[0].c_str());
  Finder finder{symbol};
  itch::parse(file.bytes(), finder);
  if (finder.locate < 0) throw std::invalid_argument("no such symbol: " + symbol);
  const Window window = Window::around(finder.price);

  FpgaChecker check(symbol, static_cast<std::uint16_t>(finder.locate), window, config);
  Packetizer packets(file.bytes());
  std::vector<std::byte> packet;
  std::uint64_t now = 0, before = 0;
  double wire_free = 0;  // in cycles from `before`
  const auto started = std::chrono::steady_clock::now();
  while (check.ok() && packets.sequence() <= limit && packets.peek(now)) {
    // Packets start at the time they were published, or, if the wire is still busy
    // with earlier ones, as soon as it is free.
    if (before) wire_free -= static_cast<double>(now - before) * FpgaSim::kClockMhz / 1000;
    check.idle(static_cast<std::uint64_t>(std::clamp(-wire_free, 0.0, 1e6)));
    wire_free = std::max(wire_free, 0.0);
    before = now;
    packets.next(packet);
    check.send(packet);
    wire_free += static_cast<double>(FpgaSim::cycles_to_send(packet.size()) + 3);
  }
  const bool ok = check.finish();
  const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();

  std::printf("%s: %llu messages, window $%.2f to $%.2f\n", symbol.c_str(),
              u(packets.sequence() - 1), window.base / 1e4, (window.base + 409'500) / 1e4);
  std::printf("quotes compared %llu, orders compared %llu: %s\n", u(check.quotes_checked()),
              u(check.orders_checked()), ok ? "all identical" : check.problem().c_str());
  std::printf("best price outside the window: %llu times\n", u(check.outside_window()));
  const auto show = [](const char* name, const Histogram& h) {
    if (h.count())
      std::printf("%-22s cycles: min %llu  p50 %llu  p99 %llu  max %llu\n", name, u(h.quantile(0)),
                  u(h.quantile(.5)), u(h.quantile(.99)), u(h.max()));
  };
  std::printf("longest burst: %u updates waiting\n", check.fpga().queue_peak());
  show("last byte -> quote", check.quote_cycles());
  show("last byte -> order out", check.order_cycles());
  std::printf("%.1f million cycles in %.1f s\n", static_cast<double>(check.fpga().cycle()) / 1e6, seconds);
  return ok ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) try {
  return run(Args(argc, argv));
} catch (const std::exception& e) {
  std::fprintf(stderr, "fpga_replay: %s\n", e.what());
  return 2;
}
