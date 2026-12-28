#include <gtest/gtest.h>

#include <random>
#include <vector>

#include "fpga/checker.hpp"
#include "itch_builder.hpp"

namespace {

constexpr std::uint16_t kLocate = 7;
constexpr Window kWindow{1'000'000};  // $100.00 to $140.95

TriggerConfig trading() {
  TriggerConfig c;
  c.enabled = true;
  c.ratio = 3;
  c.max_spread = 300;
  c.max_position = 500;
  return c;
}

// Wraps messages in a MoldUDP64 packet and keeps count of the sequence.
struct Feed {
  std::uint64_t next = 1;

  std::vector<std::byte> packet(const ItchBuilder& b, std::uint16_t count) {
    std::vector<std::byte> p(mold::kHeaderSize);
    mold::write_header(p.data(), {next, count});
    p.insert(p.end(), b.bytes().begin(), b.bytes().end());
    if (count != mold::kEndOfSession) next += count;
    return p;
  }
};

struct Rig {
  explicit Rig(const TriggerConfig& config = trading()) : check("TEST", kLocate, kWindow, config) {
    check.send(feed.packet(ItchBuilder().directory(kLocate, "TEST").system_event('Q')
                               .trading_action(kLocate, 'T'), 3));
    check.idle(50);
  }
  Feed feed;
  FpgaChecker check;
};

// Balanced quote, then a bid large enough to trigger a buy.
ItchBuilder imbalance(std::uint64_t first_ref) {
  return ItchBuilder()
      .add(kLocate, first_ref, 'B', 100, 1'100'000)
      .add(kLocate, first_ref + 1, 'S', 100, 1'100'100)
      .add(kLocate, first_ref + 2, 'B', 900, 1'100'000);
}

}  // namespace

TEST(Fpga, MatchesTheEngineOnRandomTraffic) {
  std::uint64_t orders = 0;
  for (unsigned seed = 0; seed < 12; ++seed) {
    std::mt19937 rng(seed);
    const auto pick = [&](std::uint32_t n) { return static_cast<std::uint32_t>(rng() % n); };
    TriggerConfig config = trading();
    if (seed % 2) config.max_position = 1'000'000;  // so the limit does not end the fun
    Rig rig(config);
    struct Open { std::uint64_t ref; std::uint32_t shares; bool buy; };
    std::vector<Open> open;
    std::uint64_t ref = 1 + (std::uint64_t{seed} << 40);  // large numbers too
    const auto price = [&](bool buy) {
      if (pick(20) == 0) return pick(2) ? 1'000 + pick(5000) : 9'000'000 + pick(5000);  // far away
      if (pick(50) == 0) return 1'100'000 + pick(100);  // not a whole cent
      const std::uint32_t away = 100 * pick(6);
      if (pick(3000) == 0) return 1'100'000 + away;  // may cross the other side
      return buy ? 1'100'000 - away : 1'100'100 + away;
    };
    for (int n = 0; n < 1500 && rig.check.ok(); ++n) {
      ItchBuilder b;
      const auto count = static_cast<std::uint16_t>(1 + pick(6));
      for (int i = 0; i < count; ++i) {
        const std::uint32_t action = pick(20);
        if (action < 4) {  // things the FPGA must step over, of every length
          static constexpr std::pair<std::uint16_t, char> kOther[] = {
              {26, 'L'}, {20, 'Y'}, {50, 'I'}, {44, 'P'}, {12, 'W'}, {35, 'V'}, {40, 'Q'}};
          const auto [length, type] = kOther[pick(7)];
          b.raw(length, type);
        } else if (action == 4) {
          b.add(kLocate + 1, 1'000'000'000 + ref++, 'B', 5, 1'100'500);  // another stock
        } else if (action == 5 && pick(5) == 0) {
          b.trading_action(kLocate, pick(5) ? 'T' : 'H');
        } else if (open.size() < 5 || (action < 11 && open.size() < 14)) {  // thin books trigger more
          const std::uint32_t shares = 1 + pick(pick(500) ? 300 : 999'999);
          const bool buy = pick(2);
          b.add(kLocate, ref, buy ? 'B' : 'S', shares, price(buy), pick(4) ? "" : "NITE");
          open.push_back({ref++, shares, buy});
        } else {
          Open& o = open[pick(static_cast<std::uint32_t>(open.size()))];
          const std::uint32_t some = 1 + pick(o.shares);
          if (action < 13) {
            const std::uint32_t shares = 1 + pick(300);
            b.replace(kLocate, o.ref, ref, shares, price(o.buy));
            o = {ref++, shares, o.buy};
          } else {
            if (action < 16) b.erase(kLocate, o.ref);
            else if (action < 18) b.execute(kLocate, o.ref, some);
            else if (action < 19) b.execute_at(kLocate, o.ref, some, 1'100'000);
            else b.cancel(kLocate, o.ref, some);
            o.shares -= action < 16 ? o.shares : some;
            if (o.shares == 0) { o = open.back(); open.pop_back(); }
          }
        }
      }
      const auto packet = rig.feed.packet(b, count);
      rig.check.send(packet);
      rig.check.idle(pick(3) ? pick(60) : 0);
      if (pick(4) == 0) rig.check.fpga().send(packet);         // the B feed's copy
      if (pick(9) == 0) rig.check.fpga().send(packet, 5353);   // some other program's traffic
      if (pick(9) == 0) rig.check.fpga().send(rig.feed.packet({}, 0));  // heartbeat
    }
    EXPECT_TRUE(rig.check.finish()) << "seed " << seed << ": " << rig.check.problem();
    EXPECT_GT(rig.check.quotes_checked(), 1500u);
    orders += rig.check.orders_checked();
  }
  EXPECT_GT(orders, 500u);  // otherwise this tested nothing about trading
}

TEST(Fpga, SendsAWellFormedOrder) {
  Rig rig;
  std::vector<std::byte> frame;
  rig.check.fpga().on_order = [&](const FpgaSim::OrderEvent& e) { frame = e.frame; };
  rig.check.send(rig.feed.packet(imbalance(1), 3));
  rig.check.fpga().idle(100);
  ASSERT_EQ(frame.size(), 89u);
  // The IP header checksum must add up, or every router would drop the packet.
  std::uint32_t sum = 0;
  for (std::size_t i = 14; i < 34; i += 2) sum += itch::load_be<std::uint16_t>(&frame[i]);
  while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
  EXPECT_EQ(sum, 0xFFFFu);
  EXPECT_EQ(itch::load_be<std::uint16_t>(&frame[16]), 75);  // IP length
  EXPECT_EQ(itch::load_be<std::uint16_t>(&frame[38]), 55);  // UDP length
  const auto order = ouch::EnterOrder::decode(&frame[FpgaSim::kFrameHeader]);
  EXPECT_EQ(order.price, 1'100'100u);
  EXPECT_EQ(order.cause, 6u);
  EXPECT_EQ(order.symbol.view(), "TEST");
}

// After any sign of trouble the FPGA must stop trading, even though the packets
// that follow would trigger an order.
struct Trouble {
  const char* name;
  unsigned error;
  void (*cause)(Rig&);
};
// Many orders at one price, with time to process them.
void add_orders(Rig& r, std::uint64_t count) {
  for (std::uint64_t ref = 1; ref <= count; ref += 30) {
    ItchBuilder b;
    for (std::uint64_t i = 0; i < 30; ++i) b.add(kLocate, ref + i, 'B', 1, 1'100'000);
    r.check.send(r.feed.packet(b, 30));
    r.check.idle(1000);
  }
}

// Deletes them with no pause at all, over twice as fast as the book can follow.
void delete_orders(Rig& r, std::uint64_t count) {
  for (std::uint64_t ref = 1; ref <= count; ref += 60) {
    ItchBuilder b;
    for (std::uint64_t i = 0; i < 60; ++i) b.erase(kLocate, ref + i);
    r.check.send(r.feed.packet(b, 60));
  }
}

TEST(Fpga, KeepsUpWithLongBursts) {
  Rig rig;
  for (int round = 0; round < 3; ++round) {  // the queue's pointers wrap around too
    add_orders(rig, 1200);
    delete_orders(rig, 1200);
    rig.check.idle(100'000);
  }
  EXPECT_TRUE(rig.check.finish()) << rig.check.problem();
  EXPECT_EQ(rig.check.quotes_checked(), 7200u);
  EXPECT_GT(rig.check.fpga().queue_peak(), 500u);
  EXPECT_LT(rig.check.fpga().queue_peak(), 2048u);
}

class FpgaStops : public testing::TestWithParam<Trouble> {};

TEST_P(FpgaStops, AndSendsNothingMore) {
  Rig rig;
  FpgaSim& fpga = rig.check.fpga();
  int sent = 0;
  fpga.on_quote = [](const auto&) {};
  fpga.on_order = [&](const auto&) { ++sent; };
  GetParam().cause(rig);
  fpga.idle(3000);
  EXPECT_TRUE(fpga.stale());
  EXPECT_TRUE(fpga.errors() >> GetParam().error & 1) << FpgaSim::describe(fpga.errors());
  sent = 0;
  fpga.send(rig.feed.packet(imbalance(900'000), 3));
  fpga.idle(300);
  EXPECT_EQ(sent, 0);

  fpga.reset();  // and a reset brings it back
  EXPECT_FALSE(fpga.stale());
}

INSTANTIATE_TEST_SUITE_P(
    All, FpgaStops,
    testing::Values(
        Trouble{"MissingPacket", 0, [](Rig& r) {
                  r.feed.next += 1;
                  r.check.fpga().send(r.feed.packet(ItchBuilder().add(kLocate, 1, 'B', 1, 1'100'000), 1));
                }},
        Trouble{"HeartbeatRevealsLoss", 0, [](Rig& r) {
                  r.feed.next += 1;
                  r.check.fpga().send(r.feed.packet({}, 0));
                }},
        Trouble{"TruncatedPacket", 1, [](Rig& r) {
                  auto p = r.feed.packet(imbalance(1), 3);
                  p.resize(p.size() - 30);
                  r.check.fpga().send(p);
                }},
        Trouble{"ImpossibleLength", 1, [](Rig& r) {
                  r.check.fpga().send(r.feed.packet(ItchBuilder().raw(5, 'X').add(kLocate, 1, 'B', 1, 1'100'000), 2));
                }},
        Trouble{"HugeOrder", 2, [](Rig& r) {
                  r.check.fpga().send(r.feed.packet(ItchBuilder().add(kLocate, 1, 'B', 2'000'000, 1'100'000), 1));
                }},
        Trouble{"UnknownOrder", 5, [](Rig& r) {
                  r.check.fpga().send(r.feed.packet(ItchBuilder().erase(kLocate, 12345), 1));
                }},
        Trouble{"BurstTooLong", 3, [](Rig& r) {
                  add_orders(r, 7200);
                  ASSERT_FALSE(r.check.fpga().stale());
                  delete_orders(r, 7200);
                }}),
    [](const auto& info) { return std::string(info.param.name); });

TEST(Fpga, SoftwareCanSwitchItOffAndCorrectThePosition) {
  Rig rig;
  FpgaSim& fpga = rig.check.fpga();
  fpga.on_quote = [](const auto&) {};
  int sent = 0;
  fpga.on_order = [&](const auto&) { ++sent; };
  fpga.send(rig.feed.packet(imbalance(1), 3));
  fpga.idle(100);
  EXPECT_EQ(sent, 1);
  EXPECT_EQ(fpga.position(), 100);
  fpga.adjust_position(-100);  // the order did not trade after all
  fpga.adjust_position(-250);
  EXPECT_EQ((fpga.idle(3), fpga.position()), -250);

  TriggerConfig off = trading();
  off.enabled = false;
  fpga.configure(off, kLocate, kWindow, "TEST");
  fpga.send(rig.feed.packet(ItchBuilder().erase(kLocate, 3), 1));
  fpga.send(rig.feed.packet(ItchBuilder().add(kLocate, 4, 'B', 900, 1'100'000), 1));
  fpga.idle(100);
  EXPECT_EQ(sent, 1);
}
