#include "index_series.hpp"

#include <algorithm>

namespace engine {
namespace {

constexpr std::int64_t kQuarterNs = 900 * kSecondNs;
constexpr std::int64_t kWindowNs = static_cast<std::int64_t>(kWindowValues) * kSecondNs;

}  // namespace

IndexSeries::Step IndexSeries::add(std::int64_t second_ns, std::span<const Sample> samples) {
  Step step;
  const auto uses = screen_.apply(second_ns, samples);
  // The first quarter hour at or after this second, and whether this second is in its window.
  const std::int64_t close = (second_ns + kQuarterNs - 1) / kQuarterNs * kQuarterNs;
  const bool in_window = second_ns > close - kWindowNs;
  if (scope_ == Scope::windows && !in_window) {
    return step;
  }

  IndexSecond& second = step.second.emplace();
  second.second_ns = second_ns;
  books_.clear();
  for (std::size_t i = 0; i < samples.size(); ++i) {
    if (uses[i] == Use::used) {
      books_.push_back(samples[i].book);
      second.used.push_back(samples[i].feed);
    }
  }
  second.index = calculator_.calculate(books_);
  if (in_window) {
    add_to_window(close, second);
    if (second_ns == close) {
      if (window_.values == static_cast<int>(kWindowValues)) {
        window_.cents = average_cents(cents_);
      }
      step.average = window_;
    }
  }
  return step;
}

void IndexSeries::skip(std::int64_t second_ns, std::span<const Sample> samples) {
  screen_.apply(second_ns, samples);
}

void IndexSeries::add_to_window(std::int64_t close_ns, const IndexSecond& second) {
  if (window_.close_ns != close_ns) {
    window_ = {};
    window_.close_ns = close_ns;
    window_.exchanges = second.used;
  } else if (window_.exchanges != second.used) {
    window_.changed = true;
    std::erase_if(window_.exchanges, [&](std::string_view name) {
      return std::find(second.used.begin(), second.used.end(), name) == second.used.end();
    });
  }
  if (second.index) {
    cents_[static_cast<std::size_t>(window_.values)] = second.index->cents;
    ++window_.values;
  }
}

}  // namespace engine
