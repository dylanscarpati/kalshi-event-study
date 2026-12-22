// The index second by second over a replay, and the 60-second averages Kalshi settles on.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "index.hpp"
#include "replay.hpp"

namespace engine {

struct IndexSecond {
  std::int64_t second_ns = 0;
  std::optional<IndexValue> index;     // nothing if it could not be calculated (5.5)
  std::vector<std::string_view> used;  // the exchanges it was calculated from
};

// The average over the 60 whole seconds in (close - 60 s, close]: the second at the close counts,
// the one a minute earlier does not.
struct SettlementAverage {
  std::int64_t close_ns = 0;
  std::optional<std::int64_t> cents;        // only if all 60 seconds have a value
  int values = 0;                           // how many have
  std::vector<std::string_view> exchanges;  // those used at every one of those seconds
  bool changed = false;                     // the exchanges used were not always the same
};

class IndexSeries {
 public:
  // Which seconds to calculate: all, or only those that enter an average. The filters of section
  // 5 see every second either way, so the values are the same.
  enum class Scope : std::uint8_t { all, windows };
  explicit IndexSeries(IndexOptions options = {}, Scope scope = Scope::all)
      : calculator_(options), scope_(scope) {}

  struct Step {
    std::optional<IndexSecond> second;         // if this second was calculated
    std::optional<SettlementAverage> average;  // if this second is a quarter hour
  };
  // Takes the samples Replay::run gives, second by second.
  Step add(std::int64_t second_ns, std::span<const Sample> samples);
  // The same for a second that is not to be calculated: only the filters see it.
  void skip(std::int64_t second_ns, std::span<const Sample> samples);

 private:
  void add_to_window(std::int64_t close_ns, const IndexSecond& second);

  Screen screen_;
  IndexCalculator calculator_;
  Scope scope_;
  SettlementAverage window_;  // the window being filled
  std::array<std::int64_t, kWindowValues> cents_{};
  std::vector<const Book*> books_;
};

}  // namespace engine
