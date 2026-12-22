// The index: one price from the order books of several exchanges, by the published method.
//
// Source: "CME CF Cryptocurrency Real Time Indices Methodology Guide", version 17.0, 21 September
// 2026. Section and equation numbers in the engine refer to it. analysis/index_reference.py is an
// independent implementation of the same document, and lists how each detail the document leaves
// open is read; the two must agree.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "book.hpp"
#include "fixed.hpp"
#include "replay.hpp"
#include "utc_time.hpp"

namespace engine {

// Section 6: the constants and the parameters of the Bitcoin index.
// The two limits are whole numbers so that they can be tested exactly: in binary, 1.05 - 1 > 0.05.
inline constexpr int kDeviationPerMille = 5;                     // D = 0.5%
inline constexpr int kErroneousPercent = 5;                      // section 5.3
inline constexpr std::int64_t kRetrievalLagNs = 10 * kSecondNs;  // section 5.1
inline constexpr int kTargetLevels = 100;                        // tau
inline constexpr double kLambdaShare = 0.3;                      // lambda = 1 / (0.3 v_T)

// Where the size cap applies: to a price level of the consolidated book (4.1.1 step 2 as
// written), or to each exchange's size before the sizes at a price are added up.
enum class CapScope : std::uint8_t { consolidated, each_exchange };
// Which sizes the spacing is calculated from (4.1.4 does not say): the uncapped ones the cap
// uses, whose symbols it shares, or those left after capping and uncrossing.
enum class SpacingBook : std::uint8_t { uncapped, uncrossed };

struct IndexOptions {
  CapScope cap_scope = CapScope::consolidated;
  SpacingBook spacing_book = SpacingBook::uncapped;
};

struct IndexValue {
  double value = 0;         // U.S. dollars, not rounded
  std::int64_t cents = 0;   // the value as published: to the nearest cent
  double cap = 0;           // C_T, in bitcoin, as are the next two
  double spacing = 0;       // s_T
  double depth = 0;         // v_T
  std::int64_t points = 0;  // v_T / s_T: how many points of the curve were averaged
};

// One level of the consolidated book. Sizes are in 10^-8 bitcoin: whole numbers, which a double
// holds exactly up to 9 * 10^7 bitcoin, until the cap makes some of them fractions.
struct SizeAt {
  Fixed8 price = 0;
  double size = 0;
  friend bool operator==(const SizeAt&, const SizeAt&) = default;
};
using Consolidated = std::vector<SizeAt>;  // best price first

// The steps of section 4.1, one function each, so that each can be tested by hand. Sizes are in
// 10^-8 bitcoin throughout.
namespace index_steps {

// Steps 1 and 2: the sizes at each price, added up over the exchanges. With a cap, each
// exchange's size is limited before it is added (CapScope::each_exchange).
void consolidate(std::span<const Book* const> books, Side::Kind kind, std::optional<double> cap,
                 Consolidated& out);
// Step 2a: removes equal sizes from the best bid and ask until they no longer cross.
void uncross(Consolidated& bids, Consolidated& asks);
// Eq. 4a and 4b: how many of the best levels count as samples. `levels` must not be empty.
std::size_t sample_size(std::span<const SizeAt> levels, Side::Kind kind);
// Eq. 4c to 5. `sizes` must not be empty, and is left sorted and winsorized.
double order_size_cap(std::vector<double>& sizes);
// Eq. 6h to 6j: where the density of the samples (ascending) is highest, to rounding error.
double density_peak(std::span<const double> samples, double h);
// Eq. 6a to 7. Neither side may be empty; `sizes` is working memory.
double dynamic_spacing(std::span<const SizeAt> bids, std::span<const SizeAt> asks,
                       std::vector<double>& sizes);
// Eq. 1a to 3 on the capped, uncrossed book. Fills in all but the cap; gives nothing if a side
// cannot fill one spacing.
std::optional<IndexValue> curve_index(std::span<const SizeAt> bids, std::span<const SizeAt> asks,
                                      double spacing);

}  // namespace index_steps

// Section 4.1 for the books of the exchanges that passed the filters of section 5. Gives nothing
// if no index can be calculated (5.5). Keeps its working memory between calls.
class IndexCalculator {
 public:
  explicit IndexCalculator(IndexOptions options = {}) : options_(options) {}
  std::optional<IndexValue> calculate(std::span<const Book* const> books);

 private:
  IndexOptions options_;
  Consolidated raw_bids_, raw_asks_;  // uncapped, may cross
  Consolidated bids_, asks_;          // capped and uncrossed
  std::vector<double> sizes_;
};

// Section 5: which exchanges count at a calculation time.
enum class Use : std::uint8_t {
  used,
  unavailable,  // no valid book from an unbroken connection (the replay's state is not ok)
  delayed,      // 5.1: nothing has arrived on the connection for more than 10 s
  erroneous,    // 5.2.1: a side is empty, or the book crosses
  outlier,      // 5.3: its mid is too far from the median mid
};

// 5.3 keeps an outlier out until it is back within half the limit, so one Screen must see every
// calculation time, in order, with the exchanges always in the same order.
class Screen {
 public:
  // One result per sample. The span is valid until the next call.
  std::span<const Use> apply(std::int64_t time_ns, std::span<const Sample> samples);

 private:
  std::vector<Use> uses_;
  std::vector<bool> dropped_;
};

// The index as published, to 0.01 U.S. dollars (section 7), halves up; in cents. Takes the price in
// 10^-8 dollars, where half a cent is a whole number, so that a half is seen exactly.
std::int64_t to_cents(double price);
// Kalshi's settlement value: the average of 60 published values, to the cent, halves up.
inline constexpr std::size_t kWindowValues = 60;
std::int64_t average_cents(std::span<const std::int64_t, kWindowValues> cents);

}  // namespace engine
