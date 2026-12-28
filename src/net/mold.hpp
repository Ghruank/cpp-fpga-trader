// MoldUDP64, the protocol that carries ITCH over UDP multicast.
//
// Every message has a sequence number, and a packet says which number it starts
// at. UDP loses packets, so the feed is sent twice (A and B) over separate
// routes; whatever both routes lose is requested again from a server.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <span>
#include <vector>

#include "itch.hpp"

namespace mold {

inline constexpr std::size_t kHeaderSize = 20;  // session 10, sequence 8, count 2
inline constexpr std::uint16_t kEndOfSession = 0xFFFF;
inline constexpr std::size_t kMaxPacket = 1400;
inline constexpr char kSession[11] = "SIMSESSION";

template <std::unsigned_integral T>
inline void store_be(std::byte* p, T v) {
  if constexpr (std::endian::native == std::endian::little) v = std::byteswap(v);
  std::memcpy(p, &v, sizeof v);
}

struct Header {
  std::uint64_t sequence;
  std::uint16_t count;
};

inline void write_header(std::byte* p, Header h) {
  std::memcpy(p, kSession, 10);
  store_be(p + 10, h.sequence);
  store_be(p + 18, h.count);
}
inline Header read_header(const std::byte* p) {
  return {itch::load_be<std::uint64_t>(p + 10), itch::load_be<std::uint16_t>(p + 18)};
}

// Puts messages back into order, exactly once each, from any number of feeds.
//
// `on_packet` returns quickly in the normal case, which is the next packet in
// line. A packet from the future is copied and held until the gap before it is
// filled by the other feed or by a retransmission.
class Sequencer {
 public:
  struct Stats {
    std::uint64_t packets = 0;
    std::uint64_t duplicates = 0;    // everything in it had already been delivered
    std::uint64_t held = 0;          // arrived early and had to wait
    std::uint64_t gaps = 0;          // times the stream stalled on something missing
    std::uint64_t malformed = 0;
  };
  struct Request {
    std::uint64_t sequence;
    std::uint16_t count;
  };

  explicit Sequencer(std::uint64_t first = 1) : next_(first) {}

  // Calls `deliver(sequence, message)` for each message that is now in order.
  template <class F>
  void on_packet(std::span<const std::byte> packet, F&& deliver) {
    ++stats_.packets;
    if (packet.size() < kHeaderSize) [[unlikely]] { ++stats_.malformed; return; }
    const Header h = read_header(packet.data());
    if (h.count == 0 || h.count == kEndOfSession) {
      // Heartbeats carry the next sequence number, which exposes a loss that no
      // later packet has revealed yet.
      highest_seen_ = std::max(highest_seen_, h.sequence);
      if (h.count == kEndOfSession) ended_ = true;
      return;
    }
    const std::uint64_t end = h.sequence + h.count;
    if (end <= next_) { ++stats_.duplicates; return; }
    highest_seen_ = std::max(highest_seen_, end);
    if (h.sequence > next_) [[unlikely]] {
      if (held_.empty()) ++stats_.gaps;
      if (held_.try_emplace(h.sequence, packet.begin(), packet.end()).second) ++stats_.held;
      else ++stats_.duplicates;
      return;
    }
    release(packet, h, deliver);
    while (!held_.empty() && held_.begin()->first <= next_) [[unlikely]] {
      const auto node = held_.extract(held_.begin());
      const Header early = read_header(node.mapped().data());
      if (early.sequence + early.count > next_) release(node.mapped(), early, deliver);
    }
  }

  // What to ask the retransmission server for, if anything is known to be missing.
  bool missing(Request& out) const {
    const std::uint64_t until = held_.empty() ? highest_seen_ : held_.begin()->first;
    if (until <= next_) return false;
    out = {next_, static_cast<std::uint16_t>(std::min<std::uint64_t>(until - next_, 0xFFFE))};
    return true;
  }

  std::uint64_t next() const { return next_; }
  bool finished() const { return ended_ && next_ >= highest_seen_; }
  const Stats& stats() const { return stats_; }

 private:
  template <class F>
  void release(std::span<const std::byte> packet, Header h, F& deliver) {
    const std::byte* p = packet.data() + kHeaderSize;
    const std::byte* const end = packet.data() + packet.size();
    std::uint64_t sequence = h.sequence;
    for (unsigned i = 0; i < h.count; ++i, ++sequence) {
      if (end - p < 2) [[unlikely]] { ++stats_.malformed; return; }
      const std::size_t len = itch::load_be<std::uint16_t>(p);
      if (static_cast<std::size_t>(end - p) < 2 + len) [[unlikely]] { ++stats_.malformed; return; }
      if (sequence == next_) {  // the start of the packet may be old news
        deliver(sequence, std::span(p + 2, len));
        ++next_;
      }
      p += 2 + len;
    }
  }

  std::uint64_t next_;
  std::uint64_t highest_seen_ = 0;  // one past the last message known to exist
  bool ended_ = false;
  std::map<std::uint64_t, std::vector<std::byte>> held_;
  Stats stats_;
};

}  // namespace mold
