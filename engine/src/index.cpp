#include "index.hpp"

#include <algorithm>
#include <cmath>

namespace engine {
namespace {

// A cumulative size counts as reaching a volume if it is short of it by no more than this share,
// so that rounding in 100 * (total / 100) cannot lose the last point of a curve.
constexpr double kReachTolerance = 1e-12;
// The density's search grid, in bandwidths, and how many of its cells are first tried as one.
constexpr double kPeakStep = 0.125;
constexpr std::size_t kCoarse = 8;
// Two peaks count as equally high within this share, which is far above rounding error.
constexpr double kSameHeight = 1e-12;

double total(std::span<const SizeAt> levels) {
  double sum = 0;
  for (const SizeAt& level : levels) {
    sum += level.size;
  }
  return sum;
}

// Eq. 4d and 4f, and 6c and 6d: sorts the sizes, then replaces the lowest and the highest 1% by
// their nearest neighbours that stay. Returns k.
std::size_t winsorize(std::vector<double>& sizes) {
  std::sort(sizes.begin(), sizes.end());
  const std::size_t n = sizes.size();
  const std::size_t k = n / 100;
  for (std::size_t i = 0; i < k; ++i) {
    sizes[i] = sizes[k];
    sizes[n - 1 - i] = sizes[n - 1 - k];
  }
  return k;
}

// Eq. 4g and 4h, and 6e and 6f. One sample has no deviation.
double sample_deviation(std::span<const double> values) {
  if (values.size() < 2) {
    return 0;
  }
  double sum = 0;
  for (const double value : values) {
    sum += value;
  }
  const double mean = sum / static_cast<double>(values.size());
  double squares = 0;
  for (const double value : values) {
    squares += (value - mean) * (value - mean);
  }
  return std::sqrt(squares / static_cast<double>(values.size() - 1));
}

// Eq. 6h and 6i at x, without the constant factor, which does not move the peak.
double density(std::span<const double> samples, double h, double x) {
  double sum = 0;
  for (const double sample : samples) {
    const double u = (x - sample) / h;
    sum += std::exp(-0.5 * u * u);
  }
  return sum;
}

// The slope of the density at x, up to a positive factor.
double density_slope(std::span<const double> samples, double h, double x) {
  double sum = 0;
  for (const double sample : samples) {
    const double u = (sample - x) / h;
    sum += u * std::exp(-0.5 * u * u);
  }
  return sum;
}

// The position of the first level with a positive price (5.2.2), or the size of the side. Only
// the front of the asks needs this: a bid at zero is behind every other bid.
std::size_t first_priced(const Side& side) {
  std::size_t i = 0;
  while (i < side.size() && side.level(i).price <= 0) {
    ++i;
  }
  return i;
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// Section 4.1, step by step
// ---------------------------------------------------------------------------------------------

namespace index_steps {

void consolidate(std::span<const Book* const> books, Side::Kind kind, std::optional<double> cap,
                 Consolidated& out) {
  out.clear();
  struct Reader {
    const Side* side;
    std::size_t next;
  };
  std::vector<Reader> readers;
  readers.reserve(books.size());
  for (const Book* book : books) {
    const Side& side = kind == Side::Kind::bids ? book->bids : book->asks;
    readers.push_back({&side, first_priced(side)});
  }
  // Each side is sorted, so the best price not yet taken is at the front of one of them.
  while (true) {
    const Reader* best = nullptr;
    for (const Reader& reader : readers) {
      if (reader.next < reader.side->size() &&
          (best == nullptr || reader.side->better(reader.side->level(reader.next).price,
                                                  best->side->level(best->next).price))) {
        best = &reader;
      }
    }
    if (best == nullptr) {
      return;
    }
    const Fixed8 price = best->side->level(best->next).price;
    if (price <= 0) {
      return;  // only bids at zero are left
    }
    double size = 0;
    for (Reader& reader : readers) {
      if (reader.next < reader.side->size() && reader.side->level(reader.next).price == price) {
        const auto one = static_cast<double>(reader.side->level(reader.next).qty);
        size += cap ? std::min(one, *cap) : one;
        ++reader.next;
      }
    }
    out.push_back({price, size});
  }
}

void uncross(Consolidated& bids, Consolidated& asks) {
  std::size_t i = 0;
  std::size_t j = 0;
  while (i < bids.size() && j < asks.size() && bids[i].price >= asks[j].price) {
    const double lesser = std::min(bids[i].size, asks[j].size);
    bids[i].size -= lesser;
    asks[j].size -= lesser;
    // The side with the lesser size is now exactly zero.
    i += bids[i].size == 0 ? 1 : 0;
    j += asks[j].size == 0 ? 1 : 0;
  }
  bids.erase(bids.begin(), bids.begin() + static_cast<std::ptrdiff_t>(i));
  asks.erase(asks.begin(), asks.begin() + static_cast<std::ptrdiff_t>(j));
}

std::size_t sample_size(std::span<const SizeAt> levels, Side::Kind kind) {
  // Doubles hold these products exactly for any price below 9 * 10^5 dollars, and cannot
  // overflow for a mistaken one.
  const auto best = static_cast<double>(levels.front().price);
  std::size_t within = 0;
  while (within < levels.size()) {
    const double price = 100 * static_cast<double>(levels[within].price);
    if (kind == Side::Kind::bids ? price < 95 * best : price > 105 * best) {
      break;
    }
    ++within;
  }
  return std::max(within, std::min<std::size_t>(levels.size(), 50));
}

double order_size_cap(std::vector<double>& sizes) {
  const std::size_t k = winsorize(sizes);
  const std::size_t n = sizes.size();
  // Winsorizing leaves the middle samples, k + 1 to n - k, as they were.
  double sum = 0;
  for (std::size_t i = k; i < n - k; ++i) {
    sum += sizes[i];
  }
  const double trimmed_mean = sum / static_cast<double>(n - 2 * k);
  return trimmed_mean + 5 * sample_deviation(sizes);
}

// Why this finds the global maximum. At a maximum x* of the density f, f(x* + d h) >= f(x*)
// exp(-d^2 / 2): by Jensen's inequality, as the term linear in d is the slope at x*, which is
// zero. In a cell of width w h, x* is within w h / 2 of an end, so one end is at least
// exp(-w^2 / 8) times as high as the highest point looked at. All other cells can be skipped:
// first among cells of a whole bandwidth, then among their eighths. Bisection of the slope then
// finds the peak in each cell left.
double density_peak(std::span<const double> samples, double h) {
  const double low = samples.front();
  const double high = samples.back();
  const auto cells =
      static_cast<std::size_t>(std::max(1.0, std::ceil((high - low) / (kPeakStep * h))));
  const auto at = [&](std::size_t i) {
    return low + (high - low) * static_cast<double>(i) / static_cast<double>(cells);
  };

  std::vector<double> coarse;  // the heights at cells 0, 8, 16, ... and at the last one
  for (std::size_t i = 0; i < cells; i += kCoarse) {
    coarse.push_back(density(samples, h, at(i)));
  }
  coarse.push_back(density(samples, h, high));
  double highest = *std::max_element(coarse.begin(), coarse.end());
  constexpr double kWidth = kPeakStep * static_cast<double>(kCoarse);
  const double least_coarse = highest * std::exp(-kWidth * kWidth / 8);

  struct Cell {
    std::size_t first;
    double left;
    double right;
  };
  std::vector<Cell> fine;
  for (std::size_t c = 0; c + 1 < coarse.size(); ++c) {
    if (std::max(coarse[c], coarse[c + 1]) < least_coarse) {
      continue;
    }
    const std::size_t end = std::min((c + 1) * kCoarse, cells);
    double left = coarse[c];
    for (std::size_t i = c * kCoarse; i < end; ++i) {
      const double right = i + 1 == end ? coarse[c + 1] : density(samples, h, at(i + 1));
      fine.push_back({i, left, right});
      highest = std::max(highest, right);
      left = right;
    }
  }
  const double least = highest * std::exp(-kPeakStep * kPeakStep / 8);

  double best = low;
  double best_height = -1;
  for (const Cell& cell : fine) {
    if (std::max(cell.left, cell.right) < least) {
      continue;
    }
    double a = at(cell.first);
    double b = at(cell.first + 1);
    if (density_slope(samples, h, a) < 0 || density_slope(samples, h, b) > 0) {
      continue;
    }
    while (true) {
      const double middle = 0.5 * (a + b);
      if (middle <= a || middle >= b) {
        break;  // a and b are neighbouring numbers
      }
      (density_slope(samples, h, middle) > 0 ? a : b) = middle;
    }
    const double height = density(samples, h, a);
    if (height > best_height * (1 + kSameHeight)) {  // of equal peaks, the smaller size
      best = a;
      best_height = height;
    }
  }
  return best;
}

double dynamic_spacing(std::span<const SizeAt> bids, std::span<const SizeAt> asks,
                       std::vector<double>& sizes) {
  const double by_level = std::min(total(bids), total(asks)) / kTargetLevels;  // Eq. 6a

  const auto bid_samples = bids.first(sample_size(bids, Side::Kind::bids));
  const auto ask_samples = asks.first(sample_size(asks, Side::Kind::asks));
  const auto side = total(bid_samples) < total(ask_samples) ? bid_samples : ask_samples;  // Eq. 6b
  sizes.clear();
  for (const SizeAt& level : side) {
    sizes.push_back(level.size);
  }
  double by_density = 0;  // Eq. 6j
  if (sizes.size() < 4) {
    by_density = *std::min_element(sizes.begin(), sizes.end());
  } else {
    winsorize(sizes);
    const double h =
        1.06 * sample_deviation(sizes) * std::pow(static_cast<double>(sizes.size()), -1.0 / 5);
    // Equal sizes give no bandwidth; the density's limit has its peak at that size.
    by_density = h > 0 ? density_peak(sizes, h) : sizes.front();
  }
  return std::min(by_level, by_density);  // Eq. 7
}

std::optional<IndexValue> curve_index(std::span<const SizeAt> bids, std::span<const SizeAt> asks,
                                      double spacing) {
  if (bids.empty() || asks.empty() || !(spacing > 0)) {
    return std::nullopt;
  }
  // Walks both sides at volumes s, 2s, ... (Eq. 1a to 1d) for as long as both can fill the
  // volume and the ask is within D of the mid (Eq. 2). The ask price never falls and the bid
  // price never rises with the volume, so neither does the spread: the first point beyond D
  // ends the curve. The first point always counts.
  std::vector<double> mids;
  std::size_t i = 0;
  std::size_t j = 0;
  double bid_sum = bids[0].size;
  double ask_sum = asks[0].size;
  while (true) {
    const double volume = static_cast<double>(mids.size() + 1) * spacing * (1 - kReachTolerance);
    while (bid_sum < volume && ++i < bids.size()) {
      bid_sum += bids[i].size;
    }
    while (ask_sum < volume && ++j < asks.size()) {
      ask_sum += asks[j].size;
    }
    if (i >= bids.size() || j >= asks.size()) {
      break;
    }
    const auto bid = static_cast<double>(bids[i].price);
    const auto ask = static_cast<double>(asks[j].price);
    // midSV <= D, where midSV = ask / mid - 1 = (ask - bid) / (ask + bid) (Eq. 1f).
    if (!mids.empty() && 1000 * (ask - bid) > kDeviationPerMille * (ask + bid)) {
      break;
    }
    mids.push_back((ask + bid) / 2);
  }
  if (mids.empty()) {
    return std::nullopt;
  }

  // Eq. 3. At the n-th of N points lambda v = n s / (0.3 N s) = n / (0.3 N). The sums run over
  // the distance from the first mid, which keeps every digit of the prices.
  const auto points = static_cast<double>(mids.size());
  double weights = 0;
  double weighted = 0;
  for (std::size_t n = 0; n < mids.size(); ++n) {
    const double weight = std::exp(-static_cast<double>(n + 1) / (kLambdaShare * points));
    weights += weight;
    weighted += weight * (mids[n] - mids[0]);
  }
  IndexValue out;
  const double price = mids[0] + weighted / weights;
  out.value = price / static_cast<double>(kFixedOne);
  out.cents = to_cents(price);
  out.spacing = spacing / static_cast<double>(kFixedOne);
  out.depth = points * out.spacing;
  out.points = static_cast<std::int64_t>(mids.size());
  return out;
}

}  // namespace index_steps

std::optional<IndexValue> IndexCalculator::calculate(std::span<const Book* const> books) {
  using Kind = Side::Kind;
  index_steps::consolidate(books, Kind::bids, std::nullopt, raw_bids_);
  index_steps::consolidate(books, Kind::asks, std::nullopt, raw_asks_);
  if (raw_bids_.empty() || raw_asks_.empty()) {
    return std::nullopt;
  }

  // 4.1.3: the cap, from the uncapped book before it is uncrossed.
  sizes_.clear();
  const std::size_t n_bids = index_steps::sample_size(raw_bids_, Kind::bids);
  const std::size_t n_asks = index_steps::sample_size(raw_asks_, Kind::asks);
  for (std::size_t i = 0; i < n_bids; ++i) {
    sizes_.push_back(raw_bids_[i].size);
  }
  for (std::size_t i = 0; i < n_asks; ++i) {
    sizes_.push_back(raw_asks_[i].size);
  }
  const double cap = index_steps::order_size_cap(sizes_);

  // 4.1.1 steps 2 and 2a.
  if (options_.cap_scope == CapScope::consolidated) {
    bids_ = raw_bids_;
    asks_ = raw_asks_;
    for (Consolidated* side : {&bids_, &asks_}) {
      for (SizeAt& level : *side) {
        level.size = std::min(level.size, cap);
      }
    }
  } else {
    index_steps::consolidate(books, Kind::bids, cap, bids_);
    index_steps::consolidate(books, Kind::asks, cap, asks_);
  }
  index_steps::uncross(bids_, asks_);
  if (bids_.empty() || asks_.empty()) {
    return std::nullopt;
  }

  const double spacing = options_.spacing_book == SpacingBook::uncapped
                             ? index_steps::dynamic_spacing(raw_bids_, raw_asks_, sizes_)
                             : index_steps::dynamic_spacing(bids_, asks_, sizes_);
  auto out = index_steps::curve_index(bids_, asks_, spacing);
  if (out) {
    out->cap = cap / static_cast<double>(kFixedOne);
  }
  return out;
}

// ---------------------------------------------------------------------------------------------
// Section 5: the filters
// ---------------------------------------------------------------------------------------------

std::span<const Use> Screen::apply(std::int64_t time_ns, std::span<const Sample> samples) {
  uses_.assign(samples.size(), Use::unavailable);
  dropped_.resize(samples.size(), false);
  // Four times each mid, so that the median of an even number is a whole number too. Doubles
  // hold these exactly for any sane price, and cannot overflow for a mistaken one.
  std::vector<double> mids(samples.size(), 0);
  std::vector<double> ordered;
  for (std::size_t i = 0; i < samples.size(); ++i) {
    const Sample& sample = samples[i];
    if (sample.state != State::ok || sample.book == nullptr) {
      continue;
    }
    // 5.1. The Retrieval Time (section 3) is when the book was last known to be valid, which any
    // message on its connection shows, not when it last changed.
    if (time_ns - sample.last_message_ns > kRetrievalLagNs) {
      uses_[i] = Use::delayed;
      continue;
    }
    const Side& bids = sample.book->bids;
    const Side& asks = sample.book->asks;
    const std::size_t ask = first_priced(asks);
    if (bids.empty() || bids.level(0).price <= 0 || ask == asks.size() ||
        bids.level(0).price >= asks.level(ask).price) {  // 5.2
      uses_[i] = Use::erroneous;
      continue;
    }
    uses_[i] = Use::used;
    mids[i] =
        2 * (static_cast<double>(bids.level(0).price) + static_cast<double>(asks.level(ask).price));
    ordered.push_back(mids[i]);
  }
  if (ordered.empty()) {
    return uses_;
  }
  std::sort(ordered.begin(), ordered.end());
  const std::size_t half = ordered.size() / 2;
  const double median =
      ordered.size() % 2 == 1 ? ordered[half] : (ordered[half - 1] + ordered[half]) / 2;
  for (std::size_t i = 0; i < samples.size(); ++i) {  // 5.3
    if (uses_[i] != Use::used) {
      continue;
    }
    const double off = 100 * std::abs(mids[i] - median);
    const double limit = kErroneousPercent * median;
    // Out if beyond the limit; once out, back only when within half of it.
    dropped_[i] = dropped_[i] ? 2 * off >= limit : off > limit;
    if (dropped_[i]) {
      uses_[i] = Use::outlier;
    }
  }
  return uses_;
}

// ---------------------------------------------------------------------------------------------
// Rounding and the settlement average
// ---------------------------------------------------------------------------------------------

std::int64_t to_cents(double price) {
  constexpr double kCent = static_cast<double>(kFixedOne) / 100;
  return static_cast<std::int64_t>(std::floor(price / kCent + 0.5));
}

std::int64_t average_cents(std::span<const std::int64_t, kWindowValues> cents) {
  std::int64_t sum = 0;
  for (const std::int64_t value : cents) {
    sum += value;
  }
  constexpr auto kCount = static_cast<std::int64_t>(kWindowValues);
  return (2 * sum + kCount) / (2 * kCount);  // whole numbers, so exact; values are positive
}

}  // namespace engine
