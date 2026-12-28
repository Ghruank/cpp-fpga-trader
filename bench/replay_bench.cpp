// Compares data structures by replaying the same real messages through each.
//
//   replay_bench FILE [--messages N] [--rounds N] [--cpu N] [--only NAME]
//
// Variants take turns within each round, so a laptop that slows down as it heats
// up slows all of them and not just whichever would have run last.
#include <sched.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "book_builder.hpp"
#include "itch.hpp"
#include "mapped_file.hpp"

namespace {

std::uint64_t g_limit = UINT64_MAX;
std::uint64_t g_checksum = 0;  // printed, so the compiler cannot drop the work

template <class F>
double timed(F&& f) {
  const auto start = std::chrono::steady_clock::now();
  f();
  return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count();
}

double parse_only(std::span<const std::byte> data) {
  struct Sum {
    std::uint64_t total = 0;
    void operator()(const itch::AddOrder& m) { total += m.ref + m.price; }
    void operator()(const itch::OrderExecuted& m) { total += m.ref; }
    void operator()(const itch::OrderCancel& m) { total += m.ref; }
    void operator()(const itch::OrderDelete& m) { total += m.ref; }
    void operator()(const itch::OrderReplace& m) { total += m.new_ref; }
  } sum;
  const double ns = timed([&] { itch::parse(data, sum, g_limit); });
  g_checksum += sum.total;
  return ns;
}

template <class Levels, class Orders>
double build_books(std::span<const std::byte> data) {
  // Built outside the timer: a trading system allocates before the open.
  BookBuilder<Levels, Orders> book(1 << 22);
  const double ns = timed([&] { itch::parse(data, book, g_limit); });
  g_checksum += book.open_orders();
  return ns;
}

struct Variant {
  const char* name;
  std::function<double(std::span<const std::byte>)> run;
  std::vector<double> ns_per_message;
};

}  // namespace

int main(int argc, char** argv) {
  int rounds = 3, cpu = 0;
  std::string_view only;
  if (argc < 2 || argc % 2 != 0) {
    std::fprintf(stderr, "usage: %s FILE [--messages N] [--rounds N] [--cpu N] [--only NAME]\n", argv[0]);
    return 2;
  }
  for (int i = 2; i + 1 < argc; i += 2) {
    const std::string_view flag = argv[i];
    if (flag == "--messages") g_limit = std::strtoull(argv[i + 1], nullptr, 10);
    else if (flag == "--rounds") rounds = std::max(1, std::atoi(argv[i + 1]));
    else if (flag == "--cpu") cpu = std::atoi(argv[i + 1]);
    else if (flag == "--only") only = argv[i + 1];
    else { std::fprintf(stderr, "unknown option %s\n", argv[i]); return 2; }
  }
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(cpu, &set);
  if (sched_setaffinity(0, sizeof set, &set) != 0) { std::perror("sched_setaffinity"); return 1; }

  const MappedFile file(argv[1]);
  g_limit = itch::parse(file.bytes(), [](const itch::SystemEvent&) {}, g_limit).messages;

  std::vector<Variant> variants{
      {"parse", parse_only, {}},
      {"flat", build_books<WalkingLevels, FlatOrderStore>, {}},
      {"flat-search", build_books<FlatLevels, FlatOrderStore>, {}},
      {"small-pages", build_books<FlatLevels, SmallPageOrderStore>, {}},
      {"direct", build_books<FlatLevels, DirectOrderStore>, {}},
      {"map-levels", build_books<MapLevels, FlatOrderStore>, {}},
      {"std-orders", build_books<FlatLevels, StdOrderStore>, {}},
      {"all-std", build_books<MapLevels, StdOrderStore>, {}},
  };
  if (!only.empty()) std::erase_if(variants, [&](const Variant& v) { return v.name != only; });
  if (variants.empty()) { std::fprintf(stderr, "no such variant\n"); return 2; }

  for (int r = 0; r < rounds; ++r)
    for (Variant& v : variants)
      v.ns_per_message.push_back(v.run(file.bytes()) / static_cast<double>(g_limit));

  std::printf("%llu messages, %d rounds, cpu %d\n\n%-12s %10s %10s %10s %12s\n",
              static_cast<unsigned long long>(g_limit), rounds, cpu, "variant", "median ns",
              "best ns", "worst ns", "M msgs/s");
  for (Variant& v : variants) {
    auto& t = v.ns_per_message;
    std::ranges::sort(t);
    const double median = t[t.size() / 2];
    std::printf("%-12s %10.1f %10.1f %10.1f %12.1f\n", v.name, median, t.front(), t.back(), 1e3 / median);
  }
  std::printf("\nchecksum %llu\n", static_cast<unsigned long long>(g_checksum));
}
