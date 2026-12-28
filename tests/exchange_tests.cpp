#include <gtest/gtest.h>

#include <vector>

#include "itch.hpp"
#include "itch_builder.hpp"
#include "sim/exchange.hpp"

using sim::Exchange;
using sim::QueueModel;
using itch::Side;

namespace {

// Every test message carries the same timestamp, so orders sent for one
// nanosecond earlier are at the exchange before the next message.
constexpr sim::Time kNow = ItchBuilder::kTimestamp;

struct Market {
  explicit Market(QueueModel model = QueueModel::Exact) : exchange(1, model) {
    exchange.on_fill = [this](const sim::Fill& f) { fills.push_back(f); };
    exchange.on_done = [this](sim::Time, std::uint64_t id, std::uint32_t left) {
      done.push_back({id, left});
    };
  }
  void history(const ItchBuilder& b) { itch::parse(b.bytes(), exchange); }
  std::uint64_t order(Side side, std::uint32_t shares, std::uint32_t price, bool rest) {
    const auto id = exchange.send(kNow - 1, side, shares, price, rest);
    exchange.advance_to(kNow);
    return id;
  }
  std::uint32_t filled() const {
    std::uint32_t n = 0;
    for (const auto& f : fills) n += f.shares;
    return n;
  }

  Exchange exchange;
  std::vector<sim::Fill> fills;
  std::vector<std::pair<std::uint64_t, std::uint32_t>> done;
};

}  // namespace

TEST(Exchange, TakesVisibleSharesUpToTheLimitPrice) {
  Market m;
  m.history(ItchBuilder().add(1, 1, 'S', 100, 1000).add(1, 2, 'S', 50, 1010).add(1, 3, 'S', 500, 1020));
  m.order(Side::Buy, 400, 1010, false);
  ASSERT_EQ(m.fills.size(), 2u);
  EXPECT_EQ(m.fills[0].price, 1000u);
  EXPECT_EQ(m.fills[0].shares, 100u);
  EXPECT_EQ(m.fills[1].price, 1010u);
  EXPECT_EQ(m.fills[1].shares, 50u);
  EXPECT_FALSE(m.fills[0].maker);
  EXPECT_EQ(m.done.back().second, 250u);  // cancelled, never rests
  EXPECT_EQ(m.exchange.resting(), 0u);
}

TEST(Exchange, CannotTakeTheSameSharesTwice) {
  Market m;
  m.history(ItchBuilder().add(1, 1, 'S', 100, 1000));
  m.order(Side::Buy, 80, 1000, false);
  m.order(Side::Buy, 80, 1000, false);
  EXPECT_EQ(m.filled(), 100u);
  m.history(ItchBuilder().erase(1, 1).add(1, 2, 'S', 100, 1000));  // fresh shares
  m.order(Side::Buy, 80, 1000, false);
  EXPECT_EQ(m.filled(), 180u);
}

TEST(Exchange, LateOrderMeetsTheBookAsItIsOnArrival) {
  Market m;
  m.history(ItchBuilder().add(1, 1, 'S', 100, 1000));
  m.exchange.send(kNow + 5, Side::Buy, 100, 1000, false);  // still travelling
  m.history(ItchBuilder().erase(1, 1));                    // gone before we got there
  m.exchange.advance_to(kNow + 6);
  EXPECT_EQ(m.filled(), 0u);
  EXPECT_EQ(m.done.back().second, 100u);
}

TEST(Exchange, RestingOrderWaitsForTheQueueAhead) {
  Market m;
  m.history(ItchBuilder().add(1, 1, 'B', 100, 1000).add(1, 2, 'B', 200, 1000));
  const auto id = m.order(Side::Buy, 50, 1000, true);
  m.history(ItchBuilder().add(1, 3, 'B', 500, 1000));  // behind us
  EXPECT_EQ(m.exchange.ahead_of(id), 300u);
  m.history(ItchBuilder().cancel(1, 3, 100));  // behind us: no progress
  EXPECT_EQ(m.exchange.ahead_of(id), 300u);
  m.history(ItchBuilder().erase(1, 2).execute(1, 1, 60));
  EXPECT_EQ(m.exchange.ahead_of(id), 40u);
  EXPECT_EQ(m.filled(), 0u);
  m.history(ItchBuilder().execute(1, 1, 40));
  EXPECT_EQ(m.exchange.ahead_of(id), 0u);
  EXPECT_EQ(m.filled(), 0u);  // front of the queue, but nothing has reached us
  m.history(ItchBuilder().execute(1, 3, 30));  // somebody behind us traded
  EXPECT_EQ(m.filled(), 30u);
  EXPECT_TRUE(m.fills[0].maker);
  m.history(ItchBuilder().execute(1, 3, 30));
  EXPECT_EQ(m.filled(), 50u);
  EXPECT_EQ(m.exchange.resting(), 0u);
}

TEST(Exchange, OptimisticModelIgnoresTheQueue) {
  Market m(QueueModel::Optimistic);
  m.history(ItchBuilder().add(1, 1, 'B', 100, 1000));
  m.order(Side::Buy, 50, 1000, true);
  m.history(ItchBuilder().execute(1, 1, 60));
  EXPECT_EQ(m.filled(), 50u);
}

TEST(Exchange, FillsWhenTheMarketTradesThroughOurPrice) {
  Market m;
  m.history(ItchBuilder().add(1, 1, 'B', 100, 990).add(1, 2, 'B', 100, 1000));
  m.order(Side::Buy, 50, 1000, true);
  m.history(ItchBuilder().execute(1, 1, 20));  // a trade at a worse price
  EXPECT_EQ(m.filled(), 20u);
  EXPECT_EQ(m.fills[0].price, 1000u);
  m.history(ItchBuilder().erase(1, 2).add(1, 9, 'S', 500, 995));  // offered below our bid
  EXPECT_EQ(m.filled(), 50u);
}

TEST(Exchange, CancelCanLoseTheRace) {
  Market m;
  m.history(ItchBuilder().add(1, 1, 'S', 10, 1100));
  const auto id = m.order(Side::Sell, 50, 1000, true);
  m.exchange.cancel(kNow + 5, id);
  m.history(ItchBuilder().execute(1, 1, 10));  // trades through us first
  m.exchange.advance_to(kNow + 6);
  EXPECT_EQ(m.filled(), 10u);
  ASSERT_EQ(m.done.size(), 1u);
  EXPECT_EQ(m.done[0].second, 40u);
}

TEST(Exchange, RestingOrderThatWouldCrossIsRefused) {
  Market m;
  m.history(ItchBuilder().add(1, 1, 'S', 100, 1000));
  m.order(Side::Buy, 150, 1000, true);
  EXPECT_EQ(m.filled(), 100u);
  EXPECT_EQ(m.exchange.resting(), 0u);
}
