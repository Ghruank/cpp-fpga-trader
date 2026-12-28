// Builds ITCH messages for tests, laid out by hand from the specification.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

class ItchBuilder {
 public:
  ItchBuilder& add(std::uint16_t locate, std::uint64_t ref, char side, std::uint32_t shares,
                   std::uint32_t price, std::string_view mpid = {}) {
    begin(mpid.empty() ? 'A' : 'F', mpid.empty() ? 36 : 40, locate);
    be(ref, 8); be(static_cast<std::uint8_t>(side), 1); be(shares, 4);
    text("TEST    "); be(price, 4); text(mpid);
    return *this;
  }
  ItchBuilder& execute(std::uint16_t locate, std::uint64_t ref, std::uint32_t shares) {
    begin('E', 31, locate); be(ref, 8); be(shares, 4); be(1, 8);
    return *this;
  }
  ItchBuilder& execute_at(std::uint16_t locate, std::uint64_t ref, std::uint32_t shares,
                          std::uint32_t price) {
    begin('C', 36, locate); be(ref, 8); be(shares, 4); be(1, 8); text("Y"); be(price, 4);
    return *this;
  }
  ItchBuilder& cancel(std::uint16_t locate, std::uint64_t ref, std::uint32_t shares) {
    begin('X', 23, locate); be(ref, 8); be(shares, 4);
    return *this;
  }
  ItchBuilder& erase(std::uint16_t locate, std::uint64_t ref) {
    begin('D', 19, locate); be(ref, 8);
    return *this;
  }
  ItchBuilder& replace(std::uint16_t locate, std::uint64_t ref, std::uint64_t new_ref,
                       std::uint32_t shares, std::uint32_t price) {
    begin('U', 35, locate); be(ref, 8); be(new_ref, 8); be(shares, 4); be(price, 4);
    return *this;
  }
  ItchBuilder& system_event(char event) {
    begin('S', 12, 0); be(static_cast<std::uint8_t>(event), 1);
    return *this;
  }
  ItchBuilder& directory(std::uint16_t locate, std::string_view name) {
    begin('R', 39, locate);
    for (std::size_t i = 0; i < 8; ++i) be(i < name.size() ? static_cast<std::uint8_t>(name[i]) : ' ', 1);
    out_.resize(out_.size() + 20);
    return *this;
  }
  ItchBuilder& trading_action(std::uint16_t locate, char state) {
    begin('H', 25, locate); text("TEST    "); be(static_cast<std::uint8_t>(state), 1);
    out_.resize(out_.size() + 5);
    return *this;
  }
  ItchBuilder& raw(std::uint16_t length, char type) {
    be(length, 2); be(static_cast<std::uint8_t>(type), 1);
    out_.resize(out_.size() + length - 1);
    return *this;
  }

  std::span<const std::byte> bytes() const { return out_; }
  static constexpr std::uint64_t kTimestamp = 0x123456789ABCull;

 private:
  void begin(char type, std::uint16_t length, std::uint16_t locate) {
    be(length, 2); be(static_cast<std::uint8_t>(type), 1); be(locate, 2); be(0, 2);
    be(kTimestamp, 6);
  }
  void be(std::uint64_t v, int bytes) {
    for (int i = bytes - 1; i >= 0; --i) out_.push_back(static_cast<std::byte>(v >> (8 * i)));
  }
  void text(std::string_view s) {
    for (const char c : s) out_.push_back(static_cast<std::byte>(c));
  }
  std::vector<std::byte> out_;
};
