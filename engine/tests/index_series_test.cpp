// The index over a replay: which seconds enter an average, and what is written out.
#include "index_series.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <string>
#include <vector>

#include "csv.hpp"
#include "feed_helpers.hpp"
#include "test_tapes.hpp"

namespace engine {
namespace {

using testing::fx;

constexpr std::int64_t kClose = 1'795'248'900LL * kSecondNs;  // 2026-11-21T08:15:00Z

// A series fed with two exchanges whose mids are set by hand; both have one level a side.
class Series {
 public:
  explicit Series(IndexSeries::Scope scope = IndexSeries::Scope::all) : series_({}, scope) {}

  // One second, `offset` seconds after the close, with the mid at `cents` on both exchanges.
  IndexSeries::Step add(int offset, std::int64_t cents, bool second_exchange = true) {
    const std::int64_t s = kClose + offset * kSecondNs;
    book_.clear();
    book_.bids.set((cents - 100) * kFixedOne / 100, kFixedOne);
    book_.asks.set((cents + 100) * kFixedOne / 100, kFixedOne);
    std::vector<Sample> samples(2);
    samples[0] = {.feed = "coinbase", .state = State::ok, .book = &book_, .last_message_ns = s};
    samples[1] = samples[0];
    samples[1].feed = "kraken";
    samples[1].state = second_exchange ? State::ok : State::closed;
    return series_.add(s, samples);
  }

 private:
  IndexSeries series_;
  Book book_;
};

TEST(IndexSeries, AveragesTheSixtySecondsUpToAndIncludingTheClose) {
  Series series;
  series.add(-60, 9'000'000);  // a minute before the close: not in the window
  for (int offset = -59; offset < 0; ++offset) {
    EXPECT_FALSE(series.add(offset, 6'000'000).average);
  }
  const auto step = series.add(0, 6'006'000);  // 60 dollars more, one value of sixty
  ASSERT_TRUE(step.average);
  EXPECT_EQ(step.average->close_ns, kClose);
  EXPECT_EQ(step.average->values, 60);
  EXPECT_EQ(step.average->cents, 6'000'100);
  EXPECT_FALSE(step.average->changed);
  EXPECT_EQ(step.average->exchanges, (std::vector<std::string_view>{"coinbase", "kraken"}));
  EXPECT_FALSE(series.add(1, 6'000'000).average);
}

TEST(IndexSeries, GivesNoAverageWhenASecondIsMissing) {
  Series series;
  for (int offset = -58; offset < 0; ++offset) {  // the first second of the window never came
    series.add(offset, 6'000'000);
  }
  const auto step = series.add(0, 6'000'000);
  ASSERT_TRUE(step.average);
  EXPECT_EQ(step.average->values, 59);
  EXPECT_FALSE(step.average->cents);
}

TEST(IndexSeries, NotesWhenTheExchangesChangeInsideTheWindow) {
  Series series;
  for (int offset = -59; offset < 0; ++offset) {
    series.add(offset, 6'000'000, offset != -30);
  }
  const auto step = series.add(0, 6'000'000);
  ASSERT_TRUE(step.average);
  EXPECT_TRUE(step.average->changed);
  EXPECT_EQ(step.average->exchanges, (std::vector<std::string_view>{"coinbase"}));
  EXPECT_EQ(step.average->cents, 6'000'000);
}

TEST(IndexSeries, StartsEveryWindowAfresh) {
  Series series;
  for (int offset = -59; offset <= 0; ++offset) {
    series.add(offset, 6'000'000, false);
  }
  std::optional<SettlementAverage> next;
  for (int offset = 1; offset <= 900; ++offset) {
    next = series.add(offset, 6'100'000).average;
  }
  ASSERT_TRUE(next);
  EXPECT_EQ(next->close_ns, kClose + 900 * kSecondNs);
  EXPECT_EQ(next->cents, 6'100'000);
  EXPECT_EQ(next->exchanges.size(), 2U);
  EXPECT_FALSE(next->changed);
}

TEST(IndexSeries, CanCalculateOnlyTheSecondsOfAWindow) {
  Series series(IndexSeries::Scope::windows);
  EXPECT_FALSE(series.add(-60, 6'000'000).second);
  EXPECT_TRUE(series.add(-59, 6'000'000).second);
  EXPECT_TRUE(series.add(0, 6'000'000).second);
  EXPECT_FALSE(series.add(1, 6'000'000).second);
}

TEST(IndexSeries, HasNoValueWithoutAnyBook) {
  IndexSeries series;
  const std::vector<Sample> samples(1);
  const auto step = series.add(kClose, samples);
  ASSERT_TRUE(step.second);
  EXPECT_FALSE(step.second->index);
  ASSERT_TRUE(step.average);
  EXPECT_EQ(step.average->values, 0);
}

// Section 3: the Retrieval Time is when the book was last known to be valid, not when it last
// changed. A quiet exchange whose connection is alive stays in the index.
TEST(IndexSeries, AQuietBookOnALiveConnectionStaysInTheIndex) {
  using testing::message_line;
  const auto at = [](int second) { return kClose + second * kSecondNs + kSecondNs / 2; };
  std::vector<std::string> lines = {message_line(
      at(0),
      R"({"channel":"l2_data","timestamp":"2026-11-21T08:15:00Z","sequence_num":0,"events":[{"type":"snapshot","product_id":"BTC-USD","updates":[{"side":"bid","event_time":"2026-11-21T08:15:00Z","price_level":"999","new_quantity":"1"},{"side":"offer","event_time":"2026-11-21T08:15:00Z","price_level":"1001","new_quantity":"1"}]}]})")};
  for (int i = 1; i <= 25; ++i) {
    lines.push_back(message_line(
        at(i), R"({"channel":"heartbeats","timestamp":"2026-11-21T08:15:00Z","sequence_num":)" +
                   std::to_string(i) + R"(,"events":[]})"));
  }
  // Then the connection falls silent, with nothing to show that it closed.
  lines.push_back(testing::event_line(at(45), "sent"));
  const auto dir = testing::test_path("data");
  std::filesystem::create_directories(dir / "coinbase" / "2026-11-21");
  testing::GzipWriter gz;
  for (const std::string& line : lines) {
    gz.write(line);
  }
  testing::write_file(dir / "coinbase" / "2026-11-21" / "coinbase_20261121T081500Z.jsonl.gz",
                      gz.finish());

  Replay replay(dir, {"coinbase"});
  IndexSeries series;
  std::vector<std::int64_t> with_value;
  replay.run([&](std::int64_t s, std::span<const Sample> samples) {
    if (series.add(s, samples).second->index) {
      with_value.push_back((s - kClose) / kSecondNs);
    }
  });
  // From the first book at 0.5 s to ten seconds after the last heartbeat at 25.5 s.
  ASSERT_FALSE(with_value.empty());
  EXPECT_EQ(with_value.front(), 1);
  EXPECT_EQ(with_value.back(), 35);
  EXPECT_EQ(with_value.size(), 35U);
}

// 5.3 rule 4 depends on the past, so the filters must also see seconds that are not reported.
TEST(IndexSeries, SkippedSecondsStillReachTheFilters) {
  Book near;
  near.bids.set(fx("999"), kFixedOne);
  near.asks.set(fx("1001"), kFixedOne);
  Book far;  // 6% away
  far.bids.set(fx("1059"), kFixedOne);
  far.asks.set(fx("1061"), kFixedOne);
  Book closer;  // 3% away: not close enough to come back
  closer.bids.set(fx("1029"), kFixedOne);
  closer.asks.set(fx("1031"), kFixedOne);
  const auto samples = [&](const Book& third, std::int64_t s) {
    std::vector<Sample> out(3);
    for (Sample& sample : out) {
      sample = {.feed = "coinbase", .state = State::ok, .book = &near, .last_message_ns = s};
    }
    out[2].feed = "bullish";
    out[2].book = &third;
    return out;
  };
  IndexSeries series;
  series.skip(kClose, samples(far, kClose));
  const std::int64_t next = kClose + kSecondNs;
  EXPECT_EQ(series.add(next, samples(closer, next)).second->used.size(), 2U);
}

TEST(IndexCsv, WritesPublishedPrecision) {
  std::string out;
  IndexSecond second;
  second.second_ns = kClose;
  second.index = IndexValue{57748.0549, 5'774'805, 5.25, 0.0157, 1.0205, 65};
  second.used = {"coinbase", "lmax"};
  append_index_row(out, second);
  second.index.reset();
  second.used.clear();
  append_index_row(out, second);
  EXPECT_EQ(out,
            "1795248900,57748.05,5.250000,0.015700,1.020500,65,coinbase+lmax\n"
            "1795248900,,,,,,\n");
  out.clear();
  SettlementAverage average;
  average.close_ns = kClose;
  average.values = 59;
  average.exchanges = {"kraken"};
  average.changed = true;
  append_average_row(out, average);
  average.values = 60;
  average.cents = 5'774'809;
  average.changed = false;
  append_average_row(out, average);
  EXPECT_EQ(out, "1795248900,,59,kraken,1\n1795248900,57748.09,60,kraken,0\n");
}

}  // namespace
}  // namespace engine
