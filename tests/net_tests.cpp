#include <gtest/gtest.h>

#include <algorithm>
#include <random>
#include <vector>

#include "histogram.hpp"
#include "itch_builder.hpp"
#include "net/mold.hpp"
#include "net/packetizer.hpp"
#include "ouch.hpp"
#include "trigger.hpp"

using Packet = std::vector<std::byte>;

static Packet numbered_packet(std::uint64_t first, std::uint16_t count) {
  Packet p(mold::kHeaderSize);
  mold::write_header(p.data(), {first, count});
  for (std::uint64_t s = first; s < first + count; ++s) {
    std::byte block[10];
    mold::store_be(block, std::uint16_t{8});
    mold::store_be(block + 2, s);
    p.insert(p.end(), block, block + 10);
  }
  return p;
}

// Two lossy feeds that also reorder and duplicate, plus a server that resends
// what is asked for. Every message must still come out once, in order.
TEST(Sequencer, RecoversFromLossReorderingAndDuplicates) {
  for (unsigned seed = 0; seed < 200; ++seed) {
    std::mt19937 rng(seed);
    std::vector<Packet> wire;
    std::uint64_t next = 1;
    while (next <= 500) {
      const auto count = static_cast<std::uint16_t>(1 + rng() % 5);
      for (int feed = 0; feed < 2; ++feed)
        if (rng() % 100 >= 30) wire.push_back(numbered_packet(next, count));
      next += count;
    }
    for (std::size_t i = 0; i + 4 < wire.size(); ++i) std::swap(wire[i], wire[i + rng() % 4]);
    Packet end(mold::kHeaderSize);
    mold::write_header(end.data(), {next, mold::kEndOfSession});
    wire.push_back(end);

    mold::Sequencer sequencer;
    std::uint64_t expected = 1;
    const auto deliver = [&](std::uint64_t sequence, std::span<const std::byte> m) {
      ASSERT_EQ(sequence, expected);
      ASSERT_EQ(itch::load_be<std::uint64_t>(m.data()), expected);
      ++expected;
    };
    for (const Packet& p : wire) sequencer.on_packet(p, deliver);
    mold::Sequencer::Request gap;
    for (int tries = 0; sequencer.missing(gap) && tries < 1000; ++tries) {
      ASSERT_EQ(gap.sequence, expected);
      // The server may send less than was asked for.
      sequencer.on_packet(numbered_packet(gap.sequence, std::min<std::uint16_t>(gap.count, 3)), deliver);
    }
    ASSERT_EQ(expected, next);
    ASSERT_TRUE(sequencer.finished());
    ASSERT_EQ(sequencer.stats().malformed, 0u);
  }
}

TEST(Sequencer, SurvivesDamagedPackets) {
  const Packet good = numbered_packet(1, 3);
  for (std::size_t n = 0; n < good.size(); ++n) {
    mold::Sequencer sequencer;
    std::uint64_t delivered = 0;
    sequencer.on_packet(std::span(good).first(n), [&](auto, auto) { ++delivered; });
    EXPECT_EQ(sequencer.stats().malformed, 1u) << n;
    EXPECT_EQ(sequencer.next(), 1 + delivered);
    sequencer.on_packet(good, [&](auto, auto) { ++delivered; });  // an intact copy
    EXPECT_EQ(delivered, 3u);
  }
}

TEST(Packetizer, KeepsEveryByteAndRetransmitsAnyRange) {
  ItchBuilder b;
  for (std::uint64_t i = 1; i <= 1000; ++i) {
    if (i % 3) b.add(1, i, 'B', 100, 100); else b.erase(1, i - 1);
  }
  Packetizer packets(b.bytes());
  packets.build_index();
  Packet packet, joined;
  std::uint64_t sequence = 1;
  for (mold::Header h = packets.next(packet); h.count; h = packets.next(packet)) {
    EXPECT_EQ(h.sequence, sequence);
    EXPECT_LE(packet.size(), mold::kMaxPacket);
    sequence += h.count;
    joined.insert(joined.end(), packet.begin() + mold::kHeaderSize, packet.end());
  }
  EXPECT_EQ(sequence, 1001u);
  EXPECT_TRUE(std::ranges::equal(joined, b.bytes()));

  mold::Sequencer sequencer;
  for (std::uint64_t s = 1; s <= 1000; s += 7) {
    ASSERT_EQ(packets.retransmit({s, 7}, packet).count, std::min<std::uint64_t>(7, 1001 - s));
    sequencer.on_packet(packet, [](auto, auto) {});
  }
  EXPECT_EQ(sequencer.next(), 1001u);
  EXPECT_EQ(packets.retransmit({5000, 1}, packet).count, 0);
}

TEST(Ouch, MatchesTheSpecificationByteForByte) {
  const ouch::EnterOrder order{0x01020304, itch::Side::Sell, 200, {{'I', 'N', 'T', 'C', ' ', ' ', ' ', ' '}},
                               405'100, 0xABCDEF};
  std::array<std::byte, ouch::kEnterOrderSize> out;
  order.encode(out.data());
  const std::string expected =
      std::string("O\x01\x02\x03\x04S\x00\x00\x00\xC8INTC    ", 18) +
      std::string("\x00\x00\x00\x00\x00\x06\x2E\x6C", 8) + "3YPNN" + "00000000ABCDEF" +
      std::string("\x00\x00", 2);
  EXPECT_EQ(std::string(reinterpret_cast<const char*>(out.data()), out.size()), expected);
  EXPECT_EQ(ouch::EnterOrder::decode(out.data()), order);
}

TEST(Trigger, FiresOnceAndRespectsLimits) {
  TriggerConfig c;
  c.enabled = true;
  c.max_position = 200;
  Trigger t(c);
  const Quote balanced{1000, 1100, 100, 100}, buy{1000, 1100, 400, 100}, sell{1000, 1100, 100, 400};
  EXPECT_FALSE(t.on_quote(balanced).fire);
  const Decision d = t.on_quote(buy);
  EXPECT_TRUE(d.fire);
  EXPECT_EQ(d.side, itch::Side::Buy);
  EXPECT_EQ(d.price, 1100u);
  EXPECT_FALSE(t.on_quote(buy).fire);  // still the same imbalance
  t.on_quote(balanced);
  EXPECT_TRUE(t.on_quote(buy).fire);
  t.on_quote(balanced);
  EXPECT_FALSE(t.on_quote(buy).fire);  // would make the position 300
  EXPECT_EQ(t.position(), 200);
  EXPECT_EQ(t.on_quote(sell).price, 1000u);

  EXPECT_FALSE(Trigger(c).on_quote({1000, 1200, 400, 100}).fire);  // spread too wide
  EXPECT_FALSE(Trigger(c).on_quote({1000, 0, 400, 0}).fire);       // no offers at all
  EXPECT_FALSE(Trigger(c).on_quote({1100, 1000, 400, 100}).fire);  // crossed
  EXPECT_FALSE(Trigger(c).on_quote(buy, false).fire);              // market closed
}

TEST(Histogram, QuantilesAreWithinTwoPercent) {
  Histogram h;
  for (std::uint64_t v = 1; v <= 100'000; ++v) h.record(v);
  for (const double q : {0.01, 0.5, 0.9, 0.999}) {
    const double exact = q * 100'000;
    EXPECT_GE(static_cast<double>(h.quantile(q)), exact);
    EXPECT_LE(static_cast<double>(h.quantile(q)), exact * 1.02);
  }
  EXPECT_EQ(h.quantile(1.0), 100'000u);
  EXPECT_EQ(h.max(), 100'000u);
}
