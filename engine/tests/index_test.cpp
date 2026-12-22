// The index formula, step by step, against values worked out by hand. The numbers in the comments
// are the working. Section and equation numbers refer to the document named in index.hpp.
#include "index.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <string_view>
#include <utility>
#include <vector>

#include "feed_helpers.hpp"

namespace engine {
namespace {

using testing::fx;
using namespace index_steps;
using Kind = Side::Kind;
using Rows = std::vector<std::pair<std::string_view, std::string_view>>;  // price, size

constexpr double kOne = 1e8;  // one bitcoin in the units of SizeAt

Book book(const Rows& bids, const Rows& asks) {
  Book out;
  for (const auto& [price, size] : bids) {
    out.bids.set(fx(price), fx(size));
  }
  for (const auto& [price, size] : asks) {
    out.asks.set(fx(price), fx(size));
  }
  return out;
}

Consolidated levels(const Rows& rows) {
  Consolidated out;
  for (const auto& [price, size] : rows) {
    out.push_back({fx(price), static_cast<double>(fx(size))});
  }
  return out;
}

// n levels a dollar apart, starting at `best` and getting worse, each of size 1.
Consolidated ladder(int best, int n, Kind kind) {
  Consolidated out;
  for (int i = 0; i < n; ++i) {
    out.push_back({(kind == Kind::bids ? best - i : best + i) * kFixedOne, kOne});
  }
  return out;
}

std::vector<double> range(int from, int to) {
  std::vector<double> out;
  for (int i = from; i <= to; ++i) {
    out.push_back(i);
  }
  return out;
}

// ---------------------------------------------------------------------------------------------
// 4.1.1 steps 1 and 2: the consolidated book
// ---------------------------------------------------------------------------------------------

TEST(IndexConsolidate, AddsTheSizesAtEachPriceBestFirst) {
  const Book a = book({{"100", "1"}, {"99", "2"}}, {{"101", "1"}, {"103", "5"}});
  const Book b = book({{"99.5", "4"}, {"99", "0.5"}}, {{"101", "0.25"}, {"102", "1"}});
  const std::array<const Book*, 2> books = {&a, &b};
  Consolidated out = levels({{"1", "1"}});  // what was there before is replaced
  consolidate(books, Kind::bids, std::nullopt, out);
  EXPECT_EQ(out, levels({{"100", "1"}, {"99.5", "4"}, {"99", "2.5"}}));
  consolidate(books, Kind::asks, std::nullopt, out);
  EXPECT_EQ(out, levels({{"101", "1.25"}, {"102", "1"}, {"103", "5"}}));
}

TEST(IndexConsolidate, CanCapEachExchangeBeforeAdding) {
  const Book a = book({{"100", "3"}}, {});
  const Book b = book({{"100", "1"}, {"99", "9"}}, {});
  const std::array<const Book*, 2> books = {&a, &b};
  Consolidated out;
  consolidate(books, Kind::bids, 2 * kOne, out);
  EXPECT_EQ(out, levels({{"100", "3"}, {"99", "2"}}));  // min(3,2) + min(1,2); min(9,2)
}

TEST(IndexConsolidate, LeavesOutPricesThatAreNotPositive) {  // 5.2.2
  const Book a = book({{"100", "3"}, {"0", "7"}}, {{"0", "7"}, {"101", "1"}});
  const std::array<const Book*, 1> books = {&a};
  Consolidated out;
  consolidate(books, Kind::bids, std::nullopt, out);
  EXPECT_EQ(out, levels({{"100", "3"}}));
  consolidate(books, Kind::asks, std::nullopt, out);
  EXPECT_EQ(out, levels({{"101", "1"}}));
}

TEST(IndexUncross, RemovesTheLesserSizeFromBothSidesUntilTheBookIsNotCrossed) {
  // 102x1 against 100x3 leaves 100x2; 101x1.5 leaves 100x0.5; 100x2 meets it at the same price
  // and keeps 1.5. The best bid is then 100, below the best ask of 100.5.
  Consolidated bids = levels({{"102", "1"}, {"101", "1.5"}, {"100", "2"}, {"99", "1"}});
  Consolidated asks = levels({{"100", "3"}, {"100.5", "1"}, {"103", "1"}});
  uncross(bids, asks);
  EXPECT_EQ(bids, levels({{"100", "1.5"}, {"99", "1"}}));
  EXPECT_EQ(asks, levels({{"100.5", "1"}, {"103", "1"}}));
}

TEST(IndexUncross, EqualSizesRemoveBothLevels) {
  Consolidated bids = levels({{"101", "1"}, {"99", "1"}});
  Consolidated asks = levels({{"100", "1"}, {"102", "1"}});
  uncross(bids, asks);
  EXPECT_EQ(bids, levels({{"99", "1"}}));
  EXPECT_EQ(asks, levels({{"102", "1"}}));
}

TEST(IndexUncross, StopsWhenASideIsUsedUp) {
  Consolidated bids = levels({{"105", "5"}});
  Consolidated asks = levels({{"100", "1"}, {"101", "1"}});
  uncross(bids, asks);
  EXPECT_EQ(bids, levels({{"105", "3"}}));
  EXPECT_TRUE(asks.empty());
}

TEST(IndexUncross, LeavesAnUncrossedBookAlone) {
  Consolidated bids = levels({{"99", "1"}});
  Consolidated asks = levels({{"100", "1"}});
  uncross(bids, asks);
  EXPECT_EQ(bids, levels({{"99", "1"}}));
  EXPECT_EQ(asks, levels({{"100", "1"}}));
}

// ---------------------------------------------------------------------------------------------
// 4.1.3: the size cap
// ---------------------------------------------------------------------------------------------

TEST(IndexSampleSize, CountsLevelsWithinFivePercentOfTheBest) {
  // Asks from 1000: 1050 is exactly 5% away and counts, so 51 levels. Bids from 1000: 950 is
  // the last, also 51.
  EXPECT_EQ(sample_size(ladder(1000, 200, Kind::asks), Kind::asks), 51U);
  EXPECT_EQ(sample_size(ladder(1000, 200, Kind::bids), Kind::bids), 51U);
}

TEST(IndexSampleSize, IsAtLeastFiftyOrTheWholeSide) {
  // From 100, 5% is 5 dollars: 6 levels, fewer than 50.
  EXPECT_EQ(sample_size(ladder(100, 80, Kind::bids), Kind::bids), 50U);
  EXPECT_EQ(sample_size(ladder(100, 30, Kind::bids), Kind::bids), 30U);
}

TEST(IndexSizeCap, IsTheTrimmedMeanPlusFiveDeviations) {
  // Four samples, so k = 0: mean 2.5, squared deviations 2.25 + 0.25 + 0.25 + 2.25 = 5, over 3.
  std::vector<double> sizes = {4, 1, 3, 2};
  EXPECT_DOUBLE_EQ(order_size_cap(sizes), 2.5 + 5 * std::sqrt(5.0 / 3.0));
}

TEST(IndexSizeCap, TrimsAndWinsorizesOnePercentAtEachEnd) {
  // 1 to 200 with the last replaced by a huge size: k = 2. The trimmed mean of 3..198 is 100.5.
  // Winsorized: 1, 2 become 3 and the two largest become 198, so the mean stays 100.5. Squared
  // deviations: 2 * (0.5^2 + ... + 97.5^2) = 2 * 98 * (4 * 98^2 - 1) / 12 = 627445, plus
  // 4 * 97.5^2 = 38025, together 665470, over 199.
  std::vector<double> sizes = range(1, 199);
  sizes.push_back(1e6);
  EXPECT_NEAR(order_size_cap(sizes), 100.5 + 5 * std::sqrt(665470.0 / 199.0), 1e-9);
}

TEST(IndexSizeCap, OfOneSizeIsThatSize) {
  std::vector<double> sizes = {7};
  EXPECT_EQ(order_size_cap(sizes), 7);
}

// ---------------------------------------------------------------------------------------------
// 4.1.4: the spacing
// ---------------------------------------------------------------------------------------------

// The slope of the density at x, up to a positive factor.
double slope(const std::vector<double>& samples, double h, double x) {
  double sum = 0;
  for (const double s : samples) {
    const double u = (s - x) / h;
    sum += u * std::exp(-0.5 * u * u);
  }
  return sum;
}

TEST(IndexDensityPeak, OfASymmetricSampleIsItsCentre) {
  EXPECT_NEAR(density_peak(std::vector<double>{1, 2, 2, 3}, 0.7), 2, 1e-7);
  EXPECT_NEAR(density_peak(std::vector<double>{1, 3}, 2), 2, 1e-7);  // one hump between them
}

TEST(IndexDensityPeak, IsTheHighestOfSeveralHumps) {
  // Humps far apart (10 bandwidths) do not touch: the peaks are at 10 (two samples), 0 and 20.
  EXPECT_NEAR(density_peak(std::vector<double>{0, 10, 10, 20}, 1), 10, 1e-7);
  // Two humps of equal height: the smaller size.
  EXPECT_NEAR(density_peak(std::vector<double>{0, 0, 30, 30}, 1), 0, 1e-7);
}

TEST(IndexDensityPeak, IsFoundHalfwayBetweenTwoPointsOfTheFirstGrid) {
  // The first grid has a point at every whole number. Ten samples at 10.5 lie as far from it as
  // possible: the points beside them reach 10 exp(-1/8) = 8.8, less than the 9 at zero.
  std::vector<double> samples(9, 0.0);
  samples.insert(samples.end(), 10, 10.5);
  samples.push_back(20);
  EXPECT_NEAR(density_peak(samples, 1), 10.5, 1e-7);
}

TEST(IndexDensityPeak, IsHigherThanEveryOtherPoint) {
  std::vector<double> samples;
  for (int i = 1; i <= 300; ++i) {
    samples.push_back(std::exp(0.02 * i) + (i % 7));  // lopsided, with a long tail
  }
  std::sort(samples.begin(), samples.end());
  const double h = 3.1;
  const auto height = [&](double x) {
    double sum = 0;
    for (const double s : samples) {
      sum += std::exp(-0.5 * ((s - x) / h) * ((s - x) / h));
    }
    return sum;
  };
  const double peak = density_peak(samples, h);
  EXPECT_NEAR(slope(samples, h, peak), 0, 1e-9);
  for (double x = samples.front(); x <= samples.back(); x += 0.01) {
    ASSERT_LE(height(x), height(peak) * (1 + 1e-12)) << x;
  }
}

TEST(IndexSpacing, IsTheSmallestSizeWhenTheSideHasFewerThanFourLevels) {  // Eq. 6j
  // Bids hold 60 in all, asks 1000: the bids are the lower-liquidity side, with 3 sizes. By
  // level: 60 / 100 = 0.6. The smaller of 0.6 and 0.5 wins.
  const auto bids = levels({{"100", "0.5"}, {"99", "20"}, {"98", "39.5"}});
  const auto asks = levels({{"101", "1000"}});
  std::vector<double> scratch;
  EXPECT_DOUBLE_EQ(dynamic_spacing(bids, asks, scratch), 0.5 * kOne);
}

TEST(IndexSpacing, UsesTheDensityFromFourLevelsOn) {  // Eq. 6j
  // Four sizes: the large one widens the bandwidth to about 400 and pulls the peak up to about
  // 18, so a hundredth of the side, 10.06, is the smaller. With three levels it would be 1.
  const auto bids = levels({{"100", "1"}, {"99", "2"}, {"98", "3"}, {"97", "1000"}});
  const auto asks = levels({{"101", "5000"}});
  std::vector<double> scratch;
  EXPECT_DOUBLE_EQ(dynamic_spacing(bids, asks, scratch), 10.06 * kOne);
}

TEST(IndexSpacing, IsAHundredthOfTheThinnerSideWhenThatIsSmaller) {  // Eq. 6a, 7
  const auto bids = levels({{"100", "1"}, {"99", "2"}, {"98", "1"}});
  const auto asks = levels({{"101", "9"}});
  std::vector<double> scratch;
  EXPECT_DOUBLE_EQ(dynamic_spacing(bids, asks, scratch), 0.04 * kOne);
}

TEST(IndexSpacing, UsesTheAsksWhenBothSidesAreEqual) {  // Eq. 6b: bids only if strictly less
  // Both sides hold 300. Asks: three sizes, the smallest 1. Bids: three sizes, the smallest 2.
  const auto bids = levels({{"100", "2"}, {"99", "149"}, {"98", "149"}});
  const auto asks = levels({{"101", "1"}, {"102", "149"}, {"103", "150"}});
  std::vector<double> scratch;
  EXPECT_DOUBLE_EQ(dynamic_spacing(bids, asks, scratch), 1 * kOne);
}

TEST(IndexSpacing, IsTheDensityPeakOfTheSizes) {
  // Sixty bids of 1, 2, 2 and 3 in turn: the peak is at 2 by symmetry. A 61st at half the price
  // is no sample, but raises the side's total to 1120, so that a hundredth of it is not smaller.
  Consolidated bids;
  for (int i = 0; i < 60; ++i) {
    const double size = i % 4 == 0 ? 1 : (i % 4 == 3 ? 3 : 2);
    bids.push_back({fx("1000") - i * kFixedOne / 2, size * kOne});  // all within 5%
  }
  bids.push_back({fx("500"), 1000 * kOne});  // counts in Eq. 6a, not as a sample
  Consolidated asks = levels({{"1001", "2000"}});
  std::vector<double> scratch;
  EXPECT_NEAR(dynamic_spacing(bids, asks, scratch) / kOne, 2, 1e-7);
}

TEST(IndexSpacing, OfEqualSizesIsThatSize) {  // no deviation, so no bandwidth
  Consolidated bids = ladder(1000, 200, Kind::bids);
  Consolidated asks = ladder(1001, 300, Kind::asks);
  std::vector<double> scratch;
  EXPECT_DOUBLE_EQ(dynamic_spacing(bids, asks, scratch), 1 * kOne);
}

// ---------------------------------------------------------------------------------------------
// 4.1.2: the price-volume curves and the index
// ---------------------------------------------------------------------------------------------

TEST(IndexCurve, WeighsTheMidsByTheExponentialDensity) {
  // Spacing 1. At volume 1: 1000 and 1001, mid 1000.5. At 2: 999 and 1003, mid 1001, spread
  // 1003/1001 - 1 = 0.2%. At 3: 900 and 1100, 10%: beyond D. So v_T = 2, lambda = 1 / 0.6, and
  // the weights are e^(-1/0.6) and e^(-2/0.6).
  const auto bids = levels({{"1000", "1"}, {"999", "1"}, {"900", "5"}});
  const auto asks = levels({{"1001", "1"}, {"1003", "1"}, {"1100", "5"}});
  const auto index = curve_index(bids, asks, kOne);
  ASSERT_TRUE(index);
  EXPECT_EQ(index->points, 2);
  EXPECT_DOUBLE_EQ(index->spacing, 1);
  EXPECT_DOUBLE_EQ(index->depth, 2);
  EXPECT_NEAR(index->value, 1000.5 + 0.5 / (1 + std::exp(1 / 0.6)), 1e-9);  // 1000.579434...
  EXPECT_NEAR(index->value, 1000.579434, 1e-6);
}

TEST(IndexCurve, APriceHoldsUpToAndIncludingItsCumulativeSize) {  // Eq. 1a: sum < v, sum >= v
  // Spacing 1, sizes 2 on each side: volumes 1 and 2 are both filled at the best prices, and
  // nothing is left for 3.
  const auto index = curve_index(levels({{"1000", "2"}}), levels({{"1001", "2"}}), kOne);
  ASSERT_TRUE(index);
  EXPECT_EQ(index->points, 2);
  EXPECT_DOUBLE_EQ(index->value, 1000.5);
}

TEST(IndexCurve, ADeviationOfExactlyDCounts) {  // Eq. 2: <= D
  // At volume 2 the mid is 1000 and the ask 1005: exactly 0.5%. With an ask of 1005.01 and a bid
  // of 994.99 it is just beyond.
  const auto at_limit = curve_index(levels({{"999", "1"}, {"995", "1"}}),
                                    levels({{"1001", "1"}, {"1005", "1"}}), kOne);
  ASSERT_TRUE(at_limit);
  EXPECT_EQ(at_limit->points, 2);
  const auto beyond = curve_index(levels({{"999", "1"}, {"994.99", "1"}}),
                                  levels({{"1001", "1"}, {"1005.01", "1"}}), kOne);
  ASSERT_TRUE(beyond);
  EXPECT_EQ(beyond->points, 1);
}

TEST(IndexCurve, UsesOneSpacingWhenEvenThatIsBeyondD) {  // 4.1.1 step 4
  const auto index = curve_index(levels({{"900", "3"}}), levels({{"1100", "3"}}), kOne);
  ASSERT_TRUE(index);
  EXPECT_EQ(index->points, 1);
  EXPECT_DOUBLE_EQ(index->value, 1000);
}

TEST(IndexCurve, KeepsTheLastPointWhenTheSpacingIsAHundredthOfTheThinnerSide) {
  // 100 * (total / 100) may round to just above the total; the hundredth point must still count.
  for (const std::string_view size : {"0.00000007", "0.00000035", "1.23456789", "77.77777777"}) {
    const auto bids = levels({{"1000", size}});
    const auto asks = levels({{"1001", "100"}});
    const auto index = curve_index(bids, asks, bids[0].size / 100);
    ASSERT_TRUE(index);
    EXPECT_EQ(index->points, 100) << size;
  }
}

TEST(IndexCurve, NeedsBothSidesToFillOneSpacing) {  // 5.5
  EXPECT_FALSE(curve_index(levels({{"1000", "0.5"}}), levels({{"1001", "9"}}), kOne));
  EXPECT_FALSE(curve_index({}, levels({{"1001", "9"}}), kOne));
}

// ---------------------------------------------------------------------------------------------
// The whole calculation
// ---------------------------------------------------------------------------------------------

TEST(Index, WorkedExample) {
  // Two exchanges. Consolidated: bids 1000x2, 999x2, 900x96 and asks 1001x2, 1003x2, 1100x196.
  const Book a = book({{"1000", "1"}, {"999", "2"}}, {{"1001", "2"}, {"1003", "1"}});
  const Book b = book({{"1000", "1"}, {"900", "96"}}, {{"1003", "1"}, {"1100", "196"}});
  const std::array<const Book*, 2> books = {&a, &b};
  const auto index = IndexCalculator().calculate(books);
  ASSERT_TRUE(index);
  // Cap (Eq. 4, 5): samples 2, 2, 2, 2, 96, 196: mean 50; deviations 4 * 48^2 + 46^2 + 146^2 =
  // 32648, over 5. The cap is above every size, so nothing is cut.
  EXPECT_NEAR(index->cap, 50 + 5 * std::sqrt(32648.0 / 5), 1e-9);
  // Spacing: the bids hold less (100), giving 100 / 100 = 1; their smallest size is 2.
  EXPECT_DOUBLE_EQ(index->spacing, 1);
  // Mids: 1000.5 at volumes 1 and 2, 1001 at 3 and 4, then 1000 with a 10% spread. v_T = 4,
  // weights e^(-i / 1.2) for i = 1..4.
  EXPECT_EQ(index->points, 4);
  EXPECT_DOUBLE_EQ(index->depth, 4);
  const double q = std::exp(-1 / 1.2);
  EXPECT_NEAR(index->value, 1000.5 + 0.5 * (q * q + q * q * q) / (1 + q + q * q + q * q * q), 1e-9);
}

TEST(Index, TheCapLimitsAConsolidatedLevel) {
  // 99 levels of 1 on each side and one of 1000 at the best bid: 200 samples with k = 2, so the
  // huge size is trimmed and winsorized away. The cap is 1, and the best bid enters as 1.
  Book a;
  a.asks.set(fx("1001"), fx("1"));
  a.bids.set(fx("1000"), fx("1000"));
  for (int i = 1; i < 100; ++i) {
    a.bids.set(fx("1000") - i * kFixedOne / 100, fx("1"));
    a.asks.set(fx("1001") + i * kFixedOne / 100, fx("1"));
  }
  const std::array<const Book*, 1> books = {&a};
  const auto index = IndexCalculator().calculate(books);
  ASSERT_TRUE(index);
  EXPECT_DOUBLE_EQ(index->cap, 1);
  EXPECT_DOUBLE_EQ(index->spacing, 1);  // asks are the thinner side: all sizes 1, 100 / 100 = 1
  EXPECT_EQ(index->points, 100);        // the bids can fill 100 only if the best counts as 1
  // The book is a mirror image around 1000.5.
  EXPECT_NEAR(index->value, 1000.5, 1e-9);
}

TEST(Index, HasNoValueWithoutABookOnBothSides) {
  EXPECT_FALSE(IndexCalculator().calculate({}));
  const Book a = book({{"1000", "1"}}, {});
  const std::array<const Book*, 1> books = {&a};
  EXPECT_FALSE(IndexCalculator().calculate(books));
}

TEST(Index, UncrossesBooksOfDifferentExchanges) {
  // Bids 1002x5, 998x1, 500x0.1 against asks 501x20, 999x20, 1003x1: the 501 takes the two best
  // bids and leaves 500x0.1 below 501x14. Spacing: the bids' 6.1 / 100, so one point.
  const Book a = book({{"998", "1"}}, {{"999", "20"}});
  const Book b = book({{"1002", "5"}}, {{"1003", "1"}});
  const Book c = book({{"500", "0.1"}}, {{"501", "20"}});
  const std::array<const Book*, 3> books = {&a, &b, &c};
  const auto index = IndexCalculator().calculate(books);
  ASSERT_TRUE(index);
  EXPECT_DOUBLE_EQ(index->spacing, 0.061);
  EXPECT_EQ(index->points, 1);
  EXPECT_DOUBLE_EQ(index->value, 500.5);
}

TEST(Index, TheOptionsChangeTheCapAndTheSpacing) {
  // Two exchanges with the same prices: 100 levels a side, each of size 1, but a best bid of
  // 1000 on both. Levels of the consolidated book hold 2, so the cap is 2. Capped as a level the
  // best bid enters as 2; capped by exchange it enters as 2 + 2 = 4.
  Book a;
  for (int i = 0; i < 100; ++i) {
    a.bids.set(fx("1000") - i * kFixedOne / 100, fx("1"));
    a.asks.set(fx("1001") + i * kFixedOne / 100, fx("1"));
  }
  a.bids.set(fx("1000"), fx("1000"));
  const Book b = a;
  const std::array<const Book*, 2> books = {&a, &b};
  const auto level = IndexCalculator().calculate(books);
  const auto exchange = IndexCalculator({.cap_scope = CapScope::each_exchange}).calculate(books);
  ASSERT_TRUE(level);
  ASSERT_TRUE(exchange);
  EXPECT_DOUBLE_EQ(level->cap, 2);
  EXPECT_DOUBLE_EQ(exchange->cap, 2);
  // With 2 more at the best bid, every later point of the bid curve is one level (a cent) higher.
  EXPECT_NEAR(level->value, 1000.5, 1e-9);
  EXPECT_GT(exchange->value, level->value);

  // One exchange, crossed with the other by one level of 60: uncapped, the bids hold 160 and are
  // the thinner side; after uncrossing 100 are left, so a hundredth of them is 1, not 1.6.
  Book c;
  Book d;
  for (int i = 0; i < 4; ++i) {
    c.bids.set(fx("1000") - i * kFixedOne, fx("25"));
    c.asks.set(fx("1001") + i * kFixedOne, fx("100"));
  }
  d.bids.set(fx("1003"), fx("60"));
  d.asks.set(fx("1004"), fx("100"));
  const std::array<const Book*, 2> crossing = {&c, &d};
  const auto uncapped = IndexCalculator().calculate(crossing);
  const auto uncrossed =
      IndexCalculator({.spacing_book = SpacingBook::uncrossed}).calculate(crossing);
  ASSERT_TRUE(uncapped);
  ASSERT_TRUE(uncrossed);
  EXPECT_DOUBLE_EQ(uncapped->spacing, 1.6);
  EXPECT_DOUBLE_EQ(uncrossed->spacing, 1);
}

// ---------------------------------------------------------------------------------------------
// Section 5: the filters
// ---------------------------------------------------------------------------------------------

constexpr std::int64_t kNow = 1'795'248'300LL * kSecondNs;

Sample sample(const Book& b, std::int64_t last_message_ns = kNow) {
  Sample out;
  out.state = State::ok;
  out.book = &b;
  out.last_message_ns = last_message_ns;
  return out;
}

std::vector<Use> screen(Screen& s, const std::vector<Sample>& samples) {
  const auto uses = s.apply(kNow, samples);
  return {uses.begin(), uses.end()};
}

using U = std::vector<Use>;

TEST(IndexScreen, DropsBooksThatAreNotOkOrMoreThanTenSecondsOld) {  // 5.1
  const Book good = book({{"999", "1"}}, {{"1001", "1"}});
  Sample closed = sample(good);
  closed.state = State::closed;
  Screen s;
  EXPECT_EQ(screen(s, {sample(good, kNow - kRetrievalLagNs),
                       sample(good, kNow - kRetrievalLagNs - 1), closed, Sample{}}),
            (U{Use::used, Use::delayed, Use::unavailable, Use::unavailable}));
}

TEST(IndexScreen, DropsBooksThatCrossOrLackASide) {  // 5.2.1
  const Book good = book({{"999", "1"}}, {{"1001", "1"}});
  const Book crossed = book({{"1002", "1"}}, {{"1001", "1"}});
  const Book locked = book({{"1001", "1"}}, {{"1001", "1"}});
  const Book no_bids = book({}, {{"1001", "1"}});
  const Book no_asks = book({{"999", "1"}}, {});
  const Book bad_price = book({{"999", "1"}}, {{"0", "1"}, {"1001", "1"}});  // 5.2.2: skipped
  const Book only_bad = book({{"0", "1"}}, {{"1001", "1"}});
  Screen s;
  EXPECT_EQ(screen(s, {sample(good), sample(crossed), sample(locked), sample(no_bids),
                       sample(no_asks), sample(bad_price), sample(only_bad)}),
            (U{Use::used, Use::erroneous, Use::erroneous, Use::erroneous, Use::erroneous, Use::used,
               Use::erroneous}));
}

TEST(IndexScreen, DropsAnExchangeMoreThanFivePercentFromTheMedianMid) {  // 5.3
  const Book mid1000 = book({{"999", "1"}}, {{"1001", "1"}});
  const Book mid1050 = book({{"1049", "1"}}, {{"1051", "1"}});  // exactly 5%: stays
  const Book mid1051 = book({{"1050", "1"}}, {{"1052", "1"}});
  const Book mid949 = book({{"948", "1"}}, {{"950", "1"}});
  Screen s;
  EXPECT_EQ(screen(s, {sample(mid1000), sample(mid1000), sample(mid1050), sample(mid1051),
                       sample(mid949), sample(mid1000), sample(mid1000)}),
            (U{Use::used, Use::used, Use::used, Use::outlier, Use::outlier, Use::used, Use::used}));
}

TEST(IndexScreen, TheMedianOfAnEvenNumberIsTheMiddleOfTheTwoInTheMiddle) {
  // Mids 1000 and 1106: median 1053, each 5.03% away. Mids 1000 and 1104: 1052, 4.94%.
  const Book mid1000 = book({{"999", "1"}}, {{"1001", "1"}});
  const Book mid1106 = book({{"1105", "1"}}, {{"1107", "1"}});
  const Book mid1104 = book({{"1103", "1"}}, {{"1105", "1"}});
  Screen far;
  EXPECT_EQ(screen(far, {sample(mid1000), sample(mid1106)}), (U{Use::outlier, Use::outlier}));
  Screen near;
  EXPECT_EQ(screen(near, {sample(mid1000), sample(mid1104)}), (U{Use::used, Use::used}));
}

TEST(IndexScreen, KeepsAnOutlierOutUntilItIsBackWithinHalfTheLimit) {  // 5.3 rule 4
  const Book mid1000 = book({{"999", "1"}}, {{"1001", "1"}});
  const Book mid1060 = book({{"1059", "1"}}, {{"1061", "1"}});
  const Book mid1030 = book({{"1029", "1"}}, {{"1031", "1"}});
  const Book mid1025 = book({{"1024", "1"}}, {{"1026", "1"}});  // exactly 2.5%: not yet
  const Book mid1024 = book({{"1023", "1"}}, {{"1025", "1"}});
  Screen s;
  const auto third = [&](const Book& b) {
    return screen(s, {sample(mid1000), sample(mid1000), sample(b)})[2];
  };
  EXPECT_EQ(third(mid1030), Use::used);
  EXPECT_EQ(third(mid1060), Use::outlier);
  EXPECT_EQ(third(mid1030), Use::outlier);
  EXPECT_EQ(third(mid1025), Use::outlier);
  // A break in its connection does not clear it.
  EXPECT_EQ(screen(s, {sample(mid1000), sample(mid1000), Sample{}})[2], Use::unavailable);
  EXPECT_EQ(third(mid1030), Use::outlier);
  EXPECT_EQ(third(mid1024), Use::used);
  EXPECT_EQ(third(mid1030), Use::used);
}

// ---------------------------------------------------------------------------------------------
// Rounding and the settlement average
// ---------------------------------------------------------------------------------------------

TEST(IndexRounding, IsToTheNearestCent) {
  EXPECT_EQ(to_cents(57748.124 * 1e8), 5'774'812);
  EXPECT_EQ(to_cents(57748.126 * 1e8), 5'774'813);
  EXPECT_EQ(to_cents(static_cast<double>(fx("0.125"))), 13);  // a half goes up
}

TEST(IndexRounding, SeesAHalfCentExactly) {
  // The mid is 65536.635, which binary dollars cannot hold: the nearest number is below it.
  const Book a = book({{"65536.63", "1"}}, {{"65536.64", "1"}});
  const std::array<const Book*, 1> books = {&a};
  const auto index = IndexCalculator().calculate(books);
  ASSERT_TRUE(index);
  EXPECT_EQ(index->cents, 6'553'664);
}

TEST(IndexAverage, OfSixtyValuesIsRoundedToTheNearestCent) {
  std::array<std::int64_t, kWindowValues> cents{};
  cents.fill(5'774'800);
  EXPECT_EQ(average_cents(cents), 5'774'800);
  cents[0] += 29;  // 29 / 60 of a cent
  EXPECT_EQ(average_cents(cents), 5'774'800);
  cents[1] += 1;  // 30 / 60: a half goes up
  EXPECT_EQ(average_cents(cents), 5'774'801);
}

}  // namespace
}  // namespace engine
