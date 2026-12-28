#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

#include "book_builder.hpp"
#include "reference_book.hpp"

// Does the fast book match the reference for this stock, down to `depth` levels?
template <class Builder>
bool same_book(const Builder& fast, ReferenceBook& reference, std::uint16_t locate,
               std::size_t depth) {
  for (const itch::Side side : {itch::Side::Buy, itch::Side::Sell}) {
    const auto& levels = fast.levels(locate, side);
    std::vector<ReferenceBook::LevelView> got;
    if (depth == 1) {
      if (const Level* b = levels.best()) got.push_back({level_price(side, b->key), b->orders, b->shares});
    } else {
      levels.for_each([&](const Level& l) {
        if (got.size() < depth) got.push_back({level_price(side, l.key), l.orders, l.shares});
      });
    }
    if (got != reference.levels(locate, side, depth)) return false;
  }
  return true;
}
