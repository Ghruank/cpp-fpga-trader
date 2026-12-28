// Plays the exchange: sends an ITCH file as two multicast feeds, answers
// retransmission requests, and times the orders that come back.
//
//   feed_server FILE --local IP [--speed 1] [--from HH:MM:SS] [--until HH:MM:SS]
//               [--loss 0.001] [--stamps PATH] [--cpu N] [--service-cpu N]
//
// Everything before --from is sent as fast as the receiver can be expected to
// take it, because the book needs the whole history. From then on messages go
// out at the pace of their timestamps, times --speed (0 means never slow down).
#include <atomic>
#include <cstdio>
#include <memory>
#include <random>
#include <thread>

#include "args.hpp"
#include "cpu.hpp"
#include "histogram.hpp"
#include "mapped_file.hpp"
#include "net/packetizer.hpp"
#include "net/stamps.hpp"
#include "net/udp.hpp"
#include "ouch.hpp"
#include "tsc.hpp"

namespace {

std::atomic<std::uint64_t> g_sent_up_to{1};  // messages below this may be requested
std::atomic<std::uint64_t> g_last_request{0};

struct ServiceStats {
  std::uint64_t requests = 0, resent = 0, orders = 0, untimed = 0;
  Histogram latency_ns;
};

// Answers requests and receives orders on its own core, so that neither has to
// wait for the sender.
void serve(std::stop_token stop, const Packetizer& packets, const Stamps* stamps,
           const std::string& local, net::Endpoints ep, double loss, int cpu, ServiceStats& out) {
  pin_to_cpu(cpu);
  net::UdpSocket requests, orders;
  requests.bind(local, ep.request_port);
  orders.bind(local, ep.order_port);
  std::mt19937_64 rng(99);
  std::bernoulli_distribution lost(loss);
  std::vector<std::byte> packet;
  std::array<std::byte, 2048> buf;
  while (!stop.stop_requested()) {
    ssize_t n = ::recv(orders.fd(), buf.data(), buf.size(), MSG_DONTWAIT);
    if (n == static_cast<ssize_t>(ouch::kEnterOrderSize)) {
      const std::uint64_t arrived = tsc::now();
      const auto order = ouch::EnterOrder::decode(buf.data());
      ++out.orders;
      const std::uint64_t sent = stamps ? stamps->get(order.cause) : 0;
      if (sent && arrived > sent)
        out.latency_ns.record(
            static_cast<std::uint64_t>(static_cast<double>(arrived - sent) / tsc::ticks_per_ns()));
      else
        ++out.untimed;
    }
    sockaddr_in from{};
    socklen_t from_len = sizeof from;
    n = ::recvfrom(requests.fd(), buf.data(), buf.size(), MSG_DONTWAIT,
                   reinterpret_cast<sockaddr*>(&from), &from_len);
    if (n == static_cast<ssize_t>(mold::kHeaderSize)) {
      const mold::Header r = mold::read_header(buf.data());
      ++out.requests;
      g_last_request.store(tsc::now(), std::memory_order_relaxed);
      const std::uint64_t limit = g_sent_up_to.load(std::memory_order_acquire);
      if (r.sequence >= limit) continue;
      const auto count =
          static_cast<std::uint16_t>(std::min<std::uint64_t>(r.count, limit - r.sequence));
      if (packets.retransmit({r.sequence, count}, packet).count > 0 && !lost(rng)) {
        requests.send_to(packet, from);
        ++out.resent;
      }
    }
  }
}

int run(Args args) {
  if (args.positional.size() != 1) throw std::invalid_argument("need one FILE");
  const std::string local = args.str("local", "127.0.0.1");
  const double speed = args.num("speed", 1);
  const std::uint64_t from = args.time("from", 0);
  const std::uint64_t until = args.time("until", UINT64_MAX);
  const double loss = args.num("loss", 0);
  const double fast_gap_ns = args.num("fast-gap-ns", 4000);
  const std::string stamps_path = args.str("stamps", "");
  const int cpu = static_cast<int>(args.num("cpu", -1));
  const int service_cpu = static_cast<int>(args.num("service-cpu", -1));
  args.done();

  const MappedFile file(args.positional[0].c_str());
  Packetizer packets(file.bytes());
  packets.build_index();
  std::unique_ptr<Stamps> stamps;
  if (!stamps_path.empty()) stamps = std::make_unique<Stamps>(stamps_path);

  const net::Endpoints ep;
  net::UdpSocket feed[2];
  for (int i = 0; i < 2; ++i) {
    feed[i].send_multicast_from(local);
    feed[i].set(SOL_SOCKET, SO_SNDBUF, 4 << 20);
    feed[i].connect(i == 0 ? ep.group_a : ep.group_b, ep.feed_port);
  }

  ServiceStats service;
  std::jthread service_thread([&](std::stop_token stop) {
    serve(stop, packets, stamps.get(), local, ep, loss, service_cpu, service);
  });
  pin_to_cpu(cpu);

  std::mt19937_64 rng(1);
  std::bernoulli_distribution lost(loss);
  std::uint64_t dropped[2] = {}, sent_packets = 0, both_dropped = 0, late = 0;
  const double ticks = tsc::ticks_per_ns();
  const auto wait_until = [](std::uint64_t t) { while (tsc::now() < t) _mm_pause(); };

  std::vector<std::byte> packet;
  std::uint64_t timestamp, next_fast = tsc::now(), base_ticks = 0, base_time = 0;
  while (packets.peek(timestamp) && timestamp < until) {
    if (timestamp < from || speed == 0) {
      wait_until(next_fast);
      next_fast = tsc::now() + static_cast<std::uint64_t>(fast_gap_ns * ticks);
    } else {
      if (base_ticks == 0) {
        base_ticks = tsc::now() + static_cast<std::uint64_t>(1e6 * ticks);
        base_time = timestamp;
      }
      const std::uint64_t due =
          base_ticks + static_cast<std::uint64_t>(static_cast<double>(timestamp - base_time) / speed * ticks);
      if (tsc::now() > due + static_cast<std::uint64_t>(1e4 * ticks)) ++late;
      // Heartbeats let the receiver notice a loss during a quiet spell.
      while (due > tsc::now() + static_cast<std::uint64_t>(1e9 * ticks)) {
        wait_until(tsc::now() + static_cast<std::uint64_t>(0.5e9 * ticks));
        std::array<std::byte, mold::kHeaderSize> beat;
        mold::write_header(beat.data(), {packets.sequence(), 0});
        for (auto& f : feed) f.send(beat);
      }
      wait_until(due);
    }
    const mold::Header h = packets.next(packet);
    if (h.count == 0) break;
    if (stamps) {
      const std::uint64_t t = tsc::now();
      for (unsigned i = 0; i < h.count; ++i) stamps->put(h.sequence + i, t);
    }
    const bool lose_a = lost(rng), lose_b = lost(rng);
    if (!lose_a) feed[0].send(packet);
    if (!lose_b) feed[1].send(packet);
    g_sent_up_to.store(h.sequence + h.count, std::memory_order_release);
    dropped[0] += lose_a;
    dropped[1] += lose_b;
    both_dropped += lose_a && lose_b;
    ++sent_packets;
  }

  // Say goodbye for at least 300 ms, and for as long as anyone still needs help.
  std::array<std::byte, mold::kHeaderSize> end;
  mold::write_header(end.data(), {packets.sequence(), mold::kEndOfSession});
  const std::uint64_t started = tsc::now();
  const auto recent = [&](std::uint64_t t) {
    return static_cast<double>(tsc::now() - t) < 0.3e9 * ticks;
  };
  while (recent(started) || recent(g_last_request.load(std::memory_order_relaxed))) {
    for (auto& f : feed) f.send(end);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  service_thread.request_stop();
  service_thread.join();

  const auto u = [](std::uint64_t v) { return static_cast<unsigned long long>(v); };
  std::printf("server: %llu messages in %llu packets, dropped A %llu B %llu both %llu, %llu sent late\n",
              u(packets.sequence() - 1), u(sent_packets), u(dropped[0]), u(dropped[1]),
              u(both_dropped), u(late));
  std::printf("server: %llu retransmission requests, %llu answered\n", u(service.requests),
              u(service.resent));
  std::printf("server: %llu orders received\n", u(service.orders));
  const Histogram& l = service.latency_ns;
  if (l.count())
    std::printf("server: feed sent -> order received, ns: p50 %llu  p90 %llu  p99 %llu  max %llu  (%llu timed)\n",
                u(l.quantile(.5)), u(l.quantile(.9)), u(l.quantile(.99)), u(l.max()), u(l.count()));
  return 0;
}

}  // namespace

int main(int argc, char** argv) try {
  return run(Args(argc, argv));
} catch (const std::exception& e) {
  std::fprintf(stderr, "feed_server: %s\n", e.what());
  return 2;
}
