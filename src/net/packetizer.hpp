// Cuts an ITCH file into MoldUDP64 packets the way an exchange would: messages
// published at nearly the same moment share a packet.
#pragma once

#include <algorithm>
#include <cstdint>
#include <span>
#include <vector>

#include "itch.hpp"
#include "net/mold.hpp"

class Packetizer {
 public:
  explicit Packetizer(std::span<const std::byte> file, std::uint64_t window_ns = 1000)
      : file_(file), window_ns_(window_ns) {}

  // Timestamp of the next message, or false at the end of the file.
  bool peek(std::uint64_t& timestamp) const {
    std::size_t len;
    if (!message_at(offset_, len)) return false;
    timestamp = itch::Header::decode(&file_[offset_ + 2]).timestamp;
    return true;
  }

  // Builds the next packet into `out`. Returns its header; a count of 0 means the
  // file is finished.
  mold::Header next(std::vector<std::byte>& out) {
    const mold::Header h = build(offset_, sequence_, window_ns_, 0xFFFE, out);
    offset_ += out.size() - mold::kHeaderSize;
    sequence_ += h.count;
    return h;
  }

  std::uint64_t sequence() const { return sequence_; }

  // Remembers where every 64th message starts, for `retransmit`.
  void build_index() {
    std::size_t at = 0, len;
    for (std::uint64_t i = 0; message_at(at, len); ++i, at += 2 + len)
      if (i % kIndexStep == 0) index_.push_back(at);
  }

  // As much of the requested range as fits in one packet.
  mold::Header retransmit(mold::Sequencer::Request r, std::vector<std::byte>& out) const {
    const std::uint64_t i = r.sequence - 1;
    if (r.sequence == 0 || i / kIndexStep >= index_.size()) { out.clear(); return {r.sequence, 0}; }
    std::size_t at = index_[i / kIndexStep], len;
    for (std::uint64_t k = i % kIndexStep; k > 0 && message_at(at, len); --k) at += 2 + len;
    return build(at, r.sequence, UINT64_MAX, r.count, out);
  }

 private:
  static constexpr std::uint64_t kIndexStep = 64;

  bool message_at(std::size_t at, std::size_t& len) const {
    if (file_.size() - at < 2) return false;
    len = itch::load_be<std::uint16_t>(&file_[at]);
    return file_.size() - at >= 2 + len && len >= 11;
  }

  mold::Header build(std::size_t at, std::uint64_t sequence, std::uint64_t window_ns,
                     std::uint16_t max_count, std::vector<std::byte>& out) const {
    out.resize(mold::kHeaderSize);
    mold::Header h{sequence, 0};
    std::uint64_t first = 0;
    std::size_t len;
    while (h.count < max_count && message_at(at, len) &&
           out.size() + 2 + len <= mold::kMaxPacket) {
      const std::uint64_t t = itch::Header::decode(&file_[at + 2]).timestamp;
      if (h.count == 0) first = t;
      else if (t - first > window_ns) break;
      out.insert(out.end(), &file_[at], &file_[at] + 2 + len);
      at += 2 + len;
      ++h.count;
    }
    mold::write_header(out.data(), h);
    return h;
  }

  std::span<const std::byte> file_;
  std::uint64_t window_ns_;
  std::size_t offset_ = 0;
  std::uint64_t sequence_ = 1;
  std::vector<std::size_t> index_;
};
