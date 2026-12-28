// How long does each single message take? Averages hide the slow ones, and in
// trading the slow ones tend to come exactly when the market is busy.
//
//   latency_bench FILE [--cpu N] [--messages N] [--rounds N]
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include "args.hpp"
#include "book_builder.hpp"
#include "cpu.hpp"
#include "histogram.hpp"
#include "mapped_file.hpp"
#include "tsc.hpp"

namespace {

unsigned long long u(std::uint64_t v) { return v; }

struct Timed {
  Histogram all, by_type[128];
};

template <class Builder>
void measure(std::span<const std::byte> data, std::uint64_t limit, std::size_t expected, Timed& out) {
  Builder book(expected);
  const std::byte* p = data.data();
  const std::byte* const end = p + data.size();
  const double per_ns = tsc::ticks_per_ns();
  for (std::uint64_t n = 0; end - p >= 2 && n < limit; ++n) {
    const std::size_t len = itch::load_be<std::uint16_t>(p);
    if (static_cast<std::size_t>(end - p) < 2 + len) break;
    const std::uint64_t t0 = tsc::now();
    itch::detail::dispatch(p + 2, len, book);
    const std::uint64_t t1 = tsc::now();
    const auto ns = static_cast<std::uint64_t>(static_cast<double>(t1 - t0) / per_ns);
    const auto type = static_cast<unsigned char>(p[2]);
    if (type == 'A' || type == 'F' || type == 'D' || type == 'E' || type == 'X' || type == 'U') {
      out.all.record(ns);
      out.by_type[type].record(ns);
    }
    p += 2 + len;
  }
}

void print(const std::string& name, const Histogram& h) {
  std::printf("%-26s %8llu %8llu %8llu %8llu %9llu %10llu\n", name.c_str(), u(h.quantile(.5)),
              u(h.quantile(.9)), u(h.quantile(.99)), u(h.quantile(.999)), u(h.quantile(.9999)), u(h.max()));
}

int run(Args args) {
  if (args.positional.size() != 1) throw std::invalid_argument("need one FILE");
  const int cpu = static_cast<int>(args.num("cpu", 0));
  const auto limit = static_cast<std::uint64_t>(args.num("messages", 1e18));
  const int rounds = static_cast<int>(args.num("rounds", 1));
  args.done();
  pin_to_cpu(cpu);
  const MappedFile file(args.positional[0].c_str());

  // Reading the clock twice costs something too; it is part of every number below.
  Histogram overhead;
  for (int i = 0; i < 1'000'000; ++i) {
    const std::uint64_t t0 = tsc::now(), t1 = tsc::now();
    overhead.record(static_cast<std::uint64_t>(static_cast<double>(t1 - t0) / tsc::ticks_per_ns()));
  }

  struct Variant {
    const char* name;
    void (*run)(std::span<const std::byte>, std::uint64_t, std::size_t, Timed&);
    std::size_t expected;
    Timed timed{};
  };
  std::vector<Variant> variants{
      {"flat", measure<BookBuilder<FlatLevels, FlatOrderStore>>, 1 << 22},
      {"flat, walks all levels", measure<BookBuilder<WalkingLevels, FlatOrderStore>>, 1 << 22},
      {"flat, starts small", measure<BookBuilder<FlatLevels, FlatOrderStore>>, 1 << 10},
      {"flat, 4 KB pages", measure<BookBuilder<FlatLevels, SmallPageOrderStore>>, 1 << 22},
      {"flat, direct index", measure<BookBuilder<FlatLevels, DirectOrderStore>>, 0},
      {"std::map + unordered_map", measure<BookBuilder<MapLevels, StdOrderStore>>, 1 << 22},
  };
  for (int r = 0; r < rounds; ++r)
    for (Variant& v : variants) v.run(file.bytes(), limit, v.expected, v.timed);

  std::printf("cpu %d, nanoseconds per message\n\n%-26s %8s %8s %8s %8s %9s %10s\n", cpu, "", "p50", "p90",
              "p99", "p99.9", "p99.99", "max");
  print("(reading the clock)", overhead);
  for (const Variant& v : variants) print(v.name, v.timed.all);
  std::printf("\nflat, by message type\n");
  for (const auto& [type, name] : {std::pair{'A', "add"}, {'D', "delete"}, {'U', "replace"},
                                   {'E', "execute"}, {'X', "cancel part"}})
    print(name, variants[0].timed.by_type[static_cast<unsigned char>(type)]);
  return 0;
}

}  // namespace

int main(int argc, char** argv) try {
  return run(Args(argc, argv));
} catch (const std::exception& e) {
  std::fprintf(stderr, "latency_bench: %s\n", e.what());
  return 2;
}
