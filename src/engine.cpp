// The trading engine: receives the feed, keeps every book, and sends an order
// when the trigger fires for one stock.
//
//   engine --symbol INTC --local IP --server IP [--transport socket|xdp]
//          [--interface NAME] [--check FILE] [--stamps PATH] [--cpu N]
//
// --check replays FILE directly afterwards and confirms that the network path
// produced the same books and the same orders, whatever was lost on the way.
#include <cstdio>
#include <memory>
#include <vector>

#include "args.hpp"
#include "cpu.hpp"
#include "histogram.hpp"
#include "mapped_file.hpp"
#include "net/mold.hpp"
#include "net/stamps.hpp"
#include "net/udp.hpp"
#include "net/xdp_receiver.hpp"
#include "trading_core.hpp"
#include "tsc.hpp"

namespace {

unsigned long long u(std::uint64_t v) { return v; }

void print(const char* name, const Histogram& h) {
  if (h.count())
    std::printf("engine: %-28s p50 %6llu  p90 %6llu  p99 %6llu  p99.9 %6llu  max %8llu  (%llu)\n",
                name, u(h.quantile(.5)), u(h.quantile(.9)), u(h.quantile(.99)),
                u(h.quantile(.999)), u(h.max()), u(h.count()));
}

struct Setup {
  std::string symbol, server, check;
  TriggerConfig trigger;
  double timeout_s;
  const Stamps* stamps;
};

bool same_books(const BookBuilder<>& a, const BookBuilder<>& b) {
  const auto dump = [](const FlatLevels& l) {
    std::vector<Level> v;
    l.for_each([&](const Level& x) { v.push_back(x); });
    return v;
  };
  for (unsigned locate = 0; locate < 65536; ++locate)
    for (const itch::Side s : {itch::Side::Buy, itch::Side::Sell})
      if (dump(a.levels(static_cast<std::uint16_t>(locate), s)) !=
          dump(b.levels(static_cast<std::uint16_t>(locate), s)))
        return false;
  return a.open_orders() == b.open_orders();
}

template <class Receiver>
int trade(Receiver& receiver, const Setup& setup) {
  const net::Endpoints ep;
  net::UdpSocket orders;
  orders.connect(setup.server, ep.order_port);
  const sockaddr_in request_address = net::address(setup.server, ep.request_port);

  TradingCore core(setup.symbol, setup.trigger, 1 << 22);
  mold::Sequencer sequencer;
  std::vector<ouch::EnterOrder> sent;
  sent.reserve(1 << 20);
  Histogram network, processing, decide;
  std::uint64_t requested = 0;

  const double ticks = tsc::ticks_per_ns();
  const auto ns = [&](std::uint64_t t) { return static_cast<std::uint64_t>(static_cast<double>(t) / ticks); };
  const auto after = [&](double nanos) { return tsc::now() + static_cast<std::uint64_t>(nanos * ticks); };
  std::uint64_t arrived = 0, ask_again = 0, give_up = after(setup.timeout_s * 1e9);
  std::uint64_t stalled_at = 0;

  while (!sequencer.finished()) {
    const int n = receiver.poll([&](std::span<const std::byte> packet) {
      arrived = tsc::now();
      const std::uint64_t before = sequencer.next();
      sequencer.on_packet(packet, [&](std::uint64_t sequence, std::span<const std::byte> message) {
        if (const auto order = core.on_message(sequence, message)) {
          std::array<std::byte, ouch::kEnterOrderSize> out;
          order->encode(out.data());
          orders.send(out);
          decide.record(ns(tsc::now() - arrived));
          sent.push_back(*order);
        }
      });
      if (sequencer.next() == before) return;  // a duplicate from the other feed
      processing.record(ns(tsc::now() - arrived));
      if (setup.stamps)
        if (const std::uint64_t t = setup.stamps->get(before); t && arrived > t)
          network.record(ns(arrived - t));
    });
    if (n > 0) give_up = arrived + static_cast<std::uint64_t>(setup.timeout_s * 1e9 * ticks);

    // Give the other feed 50 microseconds to fill a gap before asking for it.
    mold::Sequencer::Request gap;
    if (sequencer.missing(gap)) [[unlikely]] {
      if (stalled_at != gap.sequence) {
        stalled_at = gap.sequence;
        ask_again = after(50e3);
      } else if (tsc::now() >= ask_again) {
        std::array<std::byte, mold::kHeaderSize> request;
        mold::write_header(request.data(), {gap.sequence, gap.count});
        receiver.request_socket().send_to(request, request_address);
        ++requested;
        ask_again = after(500e3);
      }
    }
    if (n == 0) {
      if (tsc::now() > give_up) {
        std::printf("engine: gave up after %.0f s of silence\n", setup.timeout_s);
        break;
      }
      _mm_pause();
    }
  }

  const auto& s = sequencer.stats();
  std::printf("engine: %s, %llu messages, %llu packets, %llu duplicate, %llu held, %llu gaps, %llu requests\n",
              Receiver::kName, u(sequencer.next() - 1), u(s.packets), u(s.duplicates), u(s.held),
              u(s.gaps), u(requested));
  std::printf("engine: %zu orders sent, book errors %llu, malformed %llu\n", sent.size(),
              u(core.book().errors().total()), u(s.malformed + core.malformed()));
  std::printf("engine: latency in ns\n");
  print("server send -> packet seen", network);
  print("packet seen -> books updated", processing);
  print("packet seen -> order sent", decide);

  const bool finished = sequencer.finished();
  if (setup.check.empty()) return finished ? 0 : 1;

  const MappedFile file(setup.check.c_str());
  TradingCore expected(setup.symbol, setup.trigger, 1 << 22);
  std::vector<ouch::EnterOrder> expected_orders;
  std::uint64_t sequence = 1;
  const auto bytes = file.bytes();
  for (std::size_t at = 0; sequence < sequencer.next() && bytes.size() - at >= 2; ++sequence) {
    const std::size_t len = itch::load_be<std::uint16_t>(&bytes[at]);
    if (const auto o = expected.on_message(sequence, bytes.subspan(at + 2, len)))
      expected_orders.push_back(*o);
    at += 2 + len;
  }
  const bool books = same_books(core.book(), expected.book());
  const bool same_orders = sent == expected_orders;
  std::printf("engine: check: books %s, orders %s, session %s\n", books ? "match" : "DIFFER",
              same_orders ? "match" : "DIFFER", finished ? "complete" : "INCOMPLETE");
  return books && same_orders && finished ? 0 : 1;
}

int run(Args args) {
  Setup setup;
  setup.symbol = args.str("symbol", "INTC");
  setup.server = args.str("server", "127.0.0.1");
  setup.check = args.str("check", "");
  setup.timeout_s = args.num("timeout", 10);
  setup.trigger.enabled = true;
  setup.trigger.ratio = static_cast<std::uint8_t>(args.num("ratio", 4));
  setup.trigger.order_shares = static_cast<std::uint32_t>(args.num("shares", 100));
  setup.trigger.max_spread = static_cast<std::uint32_t>(args.num("max-spread", 100));
  setup.trigger.max_position = static_cast<std::uint32_t>(args.num("max-position", 1000));
  const std::string local = args.str("local", "127.0.0.1");
  const std::string transport = args.str("transport", "socket");
  const std::string interface = args.str("interface", "");
  const std::string bpf = args.str("bpf", BPF_OBJECT);
  const std::string stamps_path = args.str("stamps", "");
  const int cpu = static_cast<int>(args.num("cpu", -1));
  args.done();

  std::unique_ptr<Stamps> stamps;
  if (!stamps_path.empty()) stamps = std::make_unique<Stamps>(stamps_path);
  setup.stamps = stamps.get();
  pin_to_cpu(cpu);

  if (transport == "socket") {
    auto receiver = std::make_unique<net::SocketReceiver>(local, net::Endpoints{});
    std::puts("engine: ready");
    std::fflush(stdout);
    return trade(*receiver, setup);
  }
  if (transport == "xdp") {
    net::XdpReceiver receiver(interface, local, net::Endpoints{}, bpf);
    std::puts("engine: ready");
    std::fflush(stdout);
    return trade(receiver, setup);
  }
  throw std::invalid_argument("--transport must be socket or xdp");
}

}  // namespace

int main(int argc, char** argv) try {
  return run(Args(argc, argv));
} catch (const std::exception& e) {
  std::fprintf(stderr, "engine: %s\n", e.what());
  return 2;
}
