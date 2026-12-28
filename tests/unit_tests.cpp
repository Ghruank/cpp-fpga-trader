#include <gtest/gtest.h>

#include <random>
#include <unordered_map>
#include <vector>

#include "book_builder.hpp"
#include "compare.hpp"
#include "itch.hpp"
#include "itch_builder.hpp"

using itch::Side;

TEST(Parser, DecodesEveryField) {
  ItchBuilder b;
  b.add(7, 0x1122334455667788, 'S', 300, 1'234'500, "NITE").replace(8, 5, 6, 70, 80);
  std::vector<itch::AddOrder> adds;
  std::vector<itch::OrderReplace> replaces;
  struct Handler {
    std::vector<itch::AddOrder>& adds;
    std::vector<itch::OrderReplace>& replaces;
    void operator()(const itch::AddOrder& m) { adds.push_back(m); }
    void operator()(const itch::OrderReplace& m) { replaces.push_back(m); }
  };
  const auto stats = itch::parse(b.bytes(), Handler{adds, replaces});

  EXPECT_EQ(stats.messages, 2u);
  EXPECT_EQ(stats.malformed, 0u);
  EXPECT_EQ(stats.consumed, b.bytes().size());
  ASSERT_EQ(adds.size(), 1u);
  EXPECT_EQ(adds[0].header.locate, 7);
  EXPECT_EQ(adds[0].header.timestamp, ItchBuilder::kTimestamp);
  EXPECT_EQ(adds[0].ref, 0x1122334455667788u);
  EXPECT_EQ(adds[0].side, Side::Sell);
  EXPECT_EQ(adds[0].shares, 300u);
  EXPECT_EQ(adds[0].price, 1'234'500u);
  ASSERT_EQ(replaces.size(), 1u);
  EXPECT_EQ(replaces[0].old_ref, 5u);
  EXPECT_EQ(replaces[0].new_ref, 6u);
  EXPECT_EQ(replaces[0].shares, 70u);
  EXPECT_EQ(replaces[0].price, 80u);
}

TEST(Parser, StopsAtTruncatedMessageAndCountsBadOnes) {
  ItchBuilder b;
  b.raw(12, '?').raw(10, 'A').add(1, 1, 'B', 100, 100);
  const auto whole = b.bytes();
  int adds = 0;
  const auto count = [&](const itch::AddOrder&) { ++adds; };

  const auto stats = itch::parse(whole, count);
  EXPECT_EQ(stats.messages, 3u);
  EXPECT_EQ(stats.malformed, 2u);  // unknown type, then an "A" that is too short
  EXPECT_EQ(adds, 1);

  // Every possible cut must be safe and must never yield a partial message.
  for (std::size_t n = 0; n < whole.size(); ++n) {
    adds = 0;
    const auto cut = itch::parse(whole.first(n), count);
    EXPECT_LE(cut.consumed, n);
    EXPECT_EQ(adds, 0);
  }
}

template <class Builder>
class Book : public testing::Test {};
using Builders = testing::Types<BookBuilder<FlatLevels, FlatOrderStore>,
                                BookBuilder<MapLevels, StdOrderStore>,
                                BookBuilder<WalkingLevels, SmallPageOrderStore>,
                                BookBuilder<SortedLevels<2>, FlatOrderStore>,
                                BookBuilder<FlatLevels, DirectOrderStore>>;
TYPED_TEST_SUITE(Book, Builders);

template <class Builder>
std::vector<Level> dump(const Builder& b, std::uint16_t locate, Side side) {
  std::vector<Level> out;
  b.levels(locate, side).for_each([&](Level l) {
    l.key = level_price(side, l.key);
    out.push_back(l);
  });
  return out;
}

TYPED_TEST(Book, FollowsAnOrderThroughItsLife) {
  TypeParam book;
  const auto apply = [&](const ItchBuilder& b) { itch::parse(b.bytes(), book); };

  apply(ItchBuilder().add(1, 10, 'B', 100, 5000).add(1, 11, 'B', 50, 5000).add(1, 12, 'B', 10, 5100)
            .add(1, 20, 'S', 30, 5300).add(1, 21, 'S', 40, 5200).add(2, 30, 'S', 1, 1));
  EXPECT_EQ(dump(book, 1, Side::Buy), (std::vector<Level>{{5100, 1, 10}, {5000, 2, 150}}));
  EXPECT_EQ(dump(book, 1, Side::Sell), (std::vector<Level>{{5200, 1, 40}, {5300, 1, 30}}));
  EXPECT_EQ(dump(book, 2, Side::Sell), (std::vector<Level>{{1, 1, 1}}));

  apply(ItchBuilder().execute(1, 12, 4).cancel(1, 10, 25));  // partial: orders stay
  EXPECT_EQ(dump(book, 1, Side::Buy), (std::vector<Level>{{5100, 1, 6}, {5000, 2, 125}}));

  apply(ItchBuilder().execute_at(1, 12, 6, 5050).erase(1, 11));  // full: orders go
  EXPECT_EQ(dump(book, 1, Side::Buy), (std::vector<Level>{{5000, 1, 75}}));

  apply(ItchBuilder().replace(1, 21, 22, 500, 5250));  // keeps its stock and side
  EXPECT_EQ(dump(book, 1, Side::Sell), (std::vector<Level>{{5250, 1, 500}, {5300, 1, 30}}));

  EXPECT_EQ(book.open_orders(), 4u);
  EXPECT_EQ(book.errors().total(), 0u);
}

TYPED_TEST(Book, ReportsImpossibleMessages) {
  TypeParam book;
  ItchBuilder b;
  b.add(1, 10, 'B', 100, 5000).add(1, 10, 'B', 100, 5000);  // same reference twice
  b.erase(1, 99).execute(1, 99, 1).replace(1, 99, 100, 1, 1);  // never added
  b.execute(1, 10, 101);  // more than the order holds
  itch::parse(b.bytes(), book);
  EXPECT_EQ(book.errors().duplicate_ref, 1u);
  EXPECT_EQ(book.errors().unknown_ref, 3u);
  EXPECT_EQ(book.errors().too_many_shares, 1u);
  EXPECT_EQ(book.open_orders(), 0u);
  EXPECT_EQ(book.levels(1, Side::Buy).size(), 0u);
}

// The hash table is the easiest place to hide a bug, so drive it hard: a small
// table, heavy churn, growth, and references that are close together.
TEST(FlatOrderStore, MatchesUnorderedMapUnderChurn) {
  std::mt19937_64 rng(1);
  FlatOrderStore store(8);
  std::unordered_map<std::uint64_t, std::uint32_t> expected;
  for (int step = 0; step < 300'000; ++step) {
    const std::uint64_t ref = 1 + rng() % 3000;
    Order* found = store.find(ref);
    ASSERT_EQ(found != nullptr, expected.contains(ref));
    if (found) {
      ASSERT_EQ(found->shares, expected.at(ref));
      store.erase(found);
      expected.erase(ref);
    } else {
      const auto shares = static_cast<std::uint32_t>(step);
      ASSERT_TRUE(store.insert({ref, 1, shares, 1, Side::Buy}));
      ASSERT_FALSE(store.insert({ref, 1, 0, 1, Side::Buy}));
      expected[ref] = shares;
    }
    ASSERT_EQ(store.size(), expected.size());
  }
  for (const auto& [ref, shares] : expected) ASSERT_EQ(store.find(ref)->shares, shares);
}

TYPED_TEST(Book, MatchesReferenceOnRandomFlow) {
  for (unsigned seed = 0; seed < 20; ++seed) {
    std::mt19937 rng(seed);
    const auto pick = [&](std::uint32_t n) { return static_cast<std::uint32_t>(rng() % n); };
    TypeParam book(16);
    ReferenceBook reference;
    struct Open { std::uint64_t ref; std::uint16_t locate; std::uint32_t shares; };
    std::vector<Open> open;
    std::uint64_t next_ref = 1;

    for (int step = 0; step < 4000; ++step) {
      ItchBuilder b;
      std::uint16_t locate;
      const std::uint32_t action = open.empty() ? 0 : pick(10);
      if (action < 4) {
        locate = static_cast<std::uint16_t>(pick(3));
        const std::uint32_t shares = 1 + pick(500);
        b.add(locate, next_ref, pick(2) ? 'B' : 'S', shares, 1000 + pick(40));
        open.push_back({next_ref++, locate, shares});
      } else {
        const std::size_t i = pick(static_cast<std::uint32_t>(open.size()));
        Open& o = open[i];
        locate = o.locate;
        const std::uint32_t some = 1 + pick(o.shares);
        if (action == 4) {
          const std::uint32_t shares = 1 + pick(500);
          b.replace(locate, o.ref, next_ref, shares, 1000 + pick(40));
          o.ref = next_ref++;
          o.shares = shares;
        } else {
          if (action < 7) b.erase(locate, o.ref);
          else if (action == 7) b.execute(locate, o.ref, some);
          else if (action == 8) b.execute_at(locate, o.ref, some, 1234);
          else b.cancel(locate, o.ref, some);
          o.shares -= action < 7 ? o.shares : some;
          if (o.shares == 0) { o = open.back(); open.pop_back(); }
        }
      }
      itch::parse(b.bytes(), book);
      itch::parse(b.bytes(), reference);
      ASSERT_TRUE(same_book(book, reference, locate, SIZE_MAX)) << "seed " << seed << " step " << step;
      ASSERT_EQ(book.open_orders(), open.size());
    }
    ASSERT_EQ(book.errors().total(), 0u);
  }
}
