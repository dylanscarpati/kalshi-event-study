// How long one index value takes, for books of the size seen in the recordings: seven exchanges
// with about 50,000 levels together, of which about 4,000 a side lie within 5% of the best price.
// The books are made up, with a fixed seed.
#include <benchmark/benchmark.h>

#include <array>
#include <random>
#include <vector>

#include "book.hpp"
#include "fixed.hpp"
#include "index.hpp"

namespace engine {
namespace {

std::vector<Book> make_books() {
  std::mt19937_64 random(1);  // its sequence is fixed by the C++ standard
  constexpr Fixed8 kMid = 58'000 * kFixedOne;
  constexpr Fixed8 kCent = kFixedOne / 100;
  std::vector<Book> books(7);
  for (Book& book : books) {
    for (Side* side : {&book.bids, &book.asks}) {
      const Fixed8 sign = side == &book.bids ? -1 : 1;
      std::vector<Level> levels;
      Fixed8 away = 0;
      for (int i = 0; i < 3'600; ++i) {
        // Near the mid about 5 dollars apart, further out about 80: 580 of 3,600 within 5%.
        away += 1 + static_cast<Fixed8>(random() % (i < 580 ? 1'000 : 1'500));
        const auto part = static_cast<Fixed8>(1 + random() % 1'000);
        levels.push_back({kMid + sign * away * kCent, 40 * kFixedOne / part});
      }
      side->assign(levels);
    }
  }
  return books;
}

void BM_IndexValue(benchmark::State& state) {
  const std::vector<Book> books = make_books();
  std::array<const Book*, 7> pointers{};
  for (std::size_t i = 0; i < books.size(); ++i) {
    pointers[i] = &books[i];
  }
  IndexCalculator calculator;
  std::int64_t points = 0;
  for (auto _ : state) {
    const auto index = calculator.calculate(pointers);
    benchmark::DoNotOptimize(index);
    points = index ? index->points : 0;
  }
  state.counters["points"] = static_cast<double>(points);
}

BENCHMARK(BM_IndexValue)->Unit(benchmark::kMicrosecond);

}  // namespace
}  // namespace engine
