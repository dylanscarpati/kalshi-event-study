// The index must equal what the Python reference (analysis/index_reference.py) gives: for the
// books in index_cases.ndjson, and for the whole replay of the synthetic tapes. After changing
// the reference, run: python3 analysis/make_index_cases.py; python3 engine/tests/make_tapes.py
//
// exp() may differ in its last digit between machines, so numbers are compared with a tolerance
// that is far below the published cent.
#include <gtest/gtest.h>
#include <simdjson.h>

#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "csv.hpp"
#include "feed.hpp"
#include "index.hpp"
#include "index_series.hpp"
#include "replay.hpp"

namespace engine {
namespace {

const std::filesystem::path kTapes = ENGINE_TEST_TAPES;  // set in engine/CMakeLists.txt
const std::filesystem::path kCases = ENGINE_TEST_INDEX_CASES;

constexpr double kDollars = 1e-7;
constexpr double kShare = 1e-9;

struct NamedOption {
  std::string_view name;
  IndexOptions options;
};
constexpr std::array<NamedOption, 4> kOptions = {{
    {"consolidated/uncapped", {CapScope::consolidated, SpacingBook::uncapped}},
    {"each_exchange/uncapped", {CapScope::each_exchange, SpacingBook::uncapped}},
    {"consolidated/uncrossed", {CapScope::consolidated, SpacingBook::uncrossed}},
    {"each_exchange/uncrossed", {CapScope::each_exchange, SpacingBook::uncrossed}},
}};

void read_side(simdjson::dom::array flat, Side& side) {
  std::vector<Level> levels;
  for (std::size_t i = 0; i + 1 < flat.size(); i += 2) {
    levels.push_back({flat.at(i).get_int64().value(), flat.at(i + 1).get_int64().value()});
  }
  side.assign(levels);
}

// Calls `check` for every case of a kind; returns how many there were.
template <typename Check>
int for_each_case(std::string_view kind, const Check& check) {
  std::ifstream in(kCases);
  simdjson::dom::parser parser;
  int cases = 0;
  int line_number = 0;
  for (std::string line; std::getline(in, line);) {
    ++line_number;
    const simdjson::dom::element doc = parser.parse(line);
    if (doc["kind"].get_string().value() == kind) {
      SCOPED_TRACE("index_cases.ndjson, line " + std::to_string(line_number));
      check(doc);
      ++cases;
    }
  }
  return cases;
}

TEST(IndexReference, GivesTheSameIndexForEveryBookAndOption) {
  std::array<IndexCalculator, 4> calculators = {
      IndexCalculator(kOptions[0].options), IndexCalculator(kOptions[1].options),
      IndexCalculator(kOptions[2].options), IndexCalculator(kOptions[3].options)};
  const int cases = for_each_case("index", [&](const simdjson::dom::element& doc) {
    std::vector<Book> books;
    for (const simdjson::dom::element sides : doc["books"].get_array()) {
      Book& book = books.emplace_back();
      read_side(sides.at(0).get_array(), book.bids);
      read_side(sides.at(1).get_array(), book.asks);
    }
    std::vector<const Book*> pointers;
    for (const Book& book : books) {
      pointers.push_back(&book);
    }
    for (std::size_t i = 0; i < kOptions.size(); ++i) {
      SCOPED_TRACE(kOptions[i].name);
      const simdjson::dom::element want = doc["expected"][kOptions[i].name];
      const auto have = calculators[i].calculate(pointers);
      ASSERT_EQ(have.has_value(), !want.is_null());
      if (have) {
        const double cap = want.at(1).get_double();
        const double spacing = want.at(2).get_double();
        EXPECT_NEAR(have->value, want.at(0).get_double().value(), kDollars);
        EXPECT_EQ(have->cents, want.at(4).get_int64().value());
        EXPECT_NEAR(have->cap, cap, cap * kShare);
        EXPECT_NEAR(have->spacing, spacing, spacing * kShare);
        EXPECT_EQ(have->points, want.at(3).get_int64().value());
      }
    }
  });
  EXPECT_GE(cases, 40);
}

TEST(IndexReference, KeepsTheSameExchanges) {
  const int cases = for_each_case("screen", [](const simdjson::dom::element& doc) {
    Screen screen;
    std::int64_t now = 1'795'248'000LL * kSecondNs;
    std::size_t step = 0;
    for (const simdjson::dom::element row : doc["steps"].get_array()) {
      std::vector<Book> books(row.get_array().size());
      std::vector<Sample> samples(books.size());
      for (std::size_t i = 0; i < books.size(); ++i) {
        const simdjson::dom::element exchange = row.at(i);
        books[i].bids.set(exchange.at(2).get_int64(), 1);
        books[i].asks.set(exchange.at(3).get_int64(), 1);
        samples[i].state = exchange.at(0).get_int64().value() == 1 ? State::ok : State::closed;
        samples[i].book = &books[i];
        samples[i].last_message_ns = now - exchange.at(1).get_int64().value();
      }
      std::string used;
      for (const Use use : screen.apply(now, samples)) {
        used += use == Use::used ? '1' : '0';
      }
      ASSERT_EQ(used, doc["used"].at(step).get_string().value()) << "step " << step;
      now += kSecondNs;
      ++step;
    }
  });
  EXPECT_EQ(cases, 3);
}

// ---------------------------------------------------------------------------------------------
// The replay of the synthetic tapes
// ---------------------------------------------------------------------------------------------

std::vector<std::vector<std::string>> cells_of(std::istream& in) {
  std::vector<std::vector<std::string>> rows;
  for (std::string line; std::getline(in, line);) {
    std::vector<std::string>& row = rows.emplace_back();
    std::stringstream cells(line + ',');  // so that an empty last cell is read too
    for (std::string cell; std::getline(cells, cell, ',');) {
      row.push_back(cell);
    }
  }
  return rows;
}

// Every cell must be the same text. The cap, spacing and depth, which have six decimals, may differ
// by one in the last; the index and the average, to the cent, may not.
void expect_same_cells(const std::string& have_text, const std::string& file) {
  std::ifstream expected(kTapes / file);
  std::stringstream replayed(have_text);
  const auto want = cells_of(expected);
  const auto have = cells_of(replayed);
  ASSERT_GT(want.size(), 1U) << file;
  ASSERT_EQ(have.size(), want.size()) << file;
  for (std::size_t r = 0; r < want.size(); ++r) {
    ASSERT_EQ(have[r].size(), want[r].size()) << file << ", line " << r + 1;
    for (std::size_t c = 0; c < want[r].size(); ++c) {
      const std::string& a = want[r][c];
      const std::string& b = have[r][c];
      if (a == b) {
        continue;
      }
      const std::size_t point = a.find('.');
      ASSERT_TRUE(point != std::string::npos && a.size() - point - 1 == 6 && !b.empty())
          << file << ", line " << r + 1 << ": '" << b << "' instead of '" << a << "'";
      const double unit = std::pow(10.0, -static_cast<double>(a.size() - point - 1));
      ASSERT_NEAR(std::strtod(b.c_str(), nullptr), std::strtod(a.c_str(), nullptr), 1.01 * unit)
          << file << ", line " << r + 1;
    }
  }
}

struct IndexOutput {
  std::string index{kIndexCsvHeader};
  std::string averages{kAverageCsvHeader};
};

IndexOutput replay_index(IndexSeries::Scope scope) {
  Replay replay(kTapes, {kFeedNames.begin(), kFeedNames.end()});
  IndexSeries series({}, scope);
  IndexOutput out;
  replay.run([&](std::int64_t second_ns, std::span<const Sample> samples) {
    const IndexSeries::Step step = series.add(second_ns, samples);
    if (step.second) {
      append_index_row(out.index, *step.second);
    }
    if (step.average) {
      append_average_row(out.averages, *step.average);
    }
  });
  return out;
}

TEST(IndexReference, GivesTheSameIndexEverySecondOfTheTapes) {
  const IndexOutput out = replay_index(IndexSeries::Scope::all);
  expect_same_cells(out.index, "expected_index.csv");
  expect_same_cells(out.averages, "expected_averages.csv");
}

TEST(IndexReference, TheAverageDoesNotDependOnTheOtherSecondsBeingCalculated) {
  EXPECT_EQ(replay_index(IndexSeries::Scope::windows).averages,
            replay_index(IndexSeries::Scope::all).averages);
}

TEST(IndexReference, TwoReplaysGiveTheSameBytes) {
  EXPECT_EQ(replay_index(IndexSeries::Scope::all).index,
            replay_index(IndexSeries::Scope::all).index);
}

}  // namespace
}  // namespace engine
