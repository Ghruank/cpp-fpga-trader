// Replays real data through the fast book and the reference book together and
// compares them after every message. Stocks are independent of each other, so
// each thread takes a share of them.
//
//   verify_replay FILE [max-messages] [threads]
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#include "book_builder.hpp"
#include "compare.hpp"
#include "itch.hpp"
#include "mapped_file.hpp"

struct Shard {
  unsigned index, count;
  BookBuilder<> fast{1 << 18};
  ReferenceBook reference{};
  std::uint64_t checked = 0;
  std::uint64_t mismatches = 0;
  std::uint64_t first_bad_timestamp = 0;

  template <class M>
    requires std::invocable<ReferenceBook&, const M&>
  void operator()(const M& m) {
    const std::uint16_t locate = m.header.locate;
    if (locate % count != index) return;
    fast(m);
    reference(m);
    // The best price every time; the whole book, far slower, now and then.
    const bool full = ++checked % 256 == 0;
    if (!same_book(fast, reference, locate, full ? SIZE_MAX : 1)) {
      if (mismatches++ == 0) first_bad_timestamp = m.header.timestamp;
    }
  }
};

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: %s FILE [max-messages] [threads]\n", argv[0]);
    return 2;
  }
  const MappedFile file(argv[1]);
  const std::uint64_t limit = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : UINT64_MAX;
  const unsigned threads = argc > 3 ? static_cast<unsigned>(std::atoi(argv[3])) : 6;

  std::vector<Shard> shards;
  for (unsigned i = 0; i < threads; ++i) shards.push_back({i, threads});
  std::vector<itch::ParseStats> stats(threads);
  {
    std::vector<std::jthread> pool;
    for (unsigned i = 0; i < threads; ++i)
      pool.emplace_back([&, i] { stats[i] = itch::parse(file.bytes(), shards[i], limit); });
  }

  std::uint64_t checked = 0, bad = 0, errors = 0, open = 0;
  for (Shard& s : shards) {
    for (unsigned locate = s.index; locate < 65536; locate += s.count)
      bad += !same_book(s.fast, s.reference, static_cast<std::uint16_t>(locate), SIZE_MAX);
    if (s.mismatches)
      std::printf("shard %u: first mismatch at %llu ns\n", s.index,
                  static_cast<unsigned long long>(s.first_bad_timestamp));
    checked += s.checked;
    bad += s.mismatches + (s.fast.open_orders() != s.reference.open_orders());
    errors += s.fast.errors().total();
    open += s.fast.open_orders();
  }
  std::printf("messages %llu, malformed %llu\nbook updates checked %llu, mismatches %llu\n"
              "impossible messages %llu\nopen orders at the end %llu\n",
              static_cast<unsigned long long>(stats[0].messages),
              static_cast<unsigned long long>(stats[0].malformed),
              static_cast<unsigned long long>(checked), static_cast<unsigned long long>(bad),
              static_cast<unsigned long long>(errors), static_cast<unsigned long long>(open));
  return bad || errors || stats[0].malformed ? 1 : 0;
}
