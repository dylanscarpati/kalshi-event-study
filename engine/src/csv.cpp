#include "csv.hpp"

#include <array>
#include <charconv>
#include <cstdio>

#include "utc_time.hpp"

namespace engine {
namespace {

void append_integer(std::string& out, std::int64_t value) {
  std::array<char, 24> digits{};
  const auto written = std::to_chars(digits.data(), digits.data() + digits.size(), value);
  out.append(digits.data(), written.ptr);
}

// The best level of a side as "price,size", or "," if the side is empty.
void append_best(std::string& out, const Side* side) {
  if (side != nullptr && !side->empty()) {
    append_fixed8(out, side->level(0).price);
    out += ',';
    append_fixed8(out, side->level(0).qty);
  } else {
    out += ',';
  }
}

// Cents as dollars with two decimals. Prices are positive.
void append_cents(std::string& out, std::int64_t cents) {
  append_integer(out, cents / 100);
  out += '.';
  out += static_cast<char>('0' + cents / 10 % 10);
  out += static_cast<char>('0' + cents % 10);
}

void append_six_decimals(std::string& out, double value) {
  std::array<char, 64> text{};
  std::snprintf(text.data(), text.size(), "%.6f", value);
  out += text.data();
}

void append_names(std::string& out, std::span<const std::string_view> names) {
  for (std::size_t i = 0; i < names.size(); ++i) {
    out += i == 0 ? "" : "+";
    out += names[i];
  }
}

}  // namespace

void append_csv_rows(std::string& out, std::int64_t second_ns, std::span<const Sample> samples) {
  for (const Sample& sample : samples) {
    append_integer(out, second_ns / kSecondNs);
    out += ',';
    out += sample.feed;
    out += ',';
    out += name_of(sample.state);
    out += ',';
    append_best(out, sample.book != nullptr ? &sample.book->bids : nullptr);
    out += ',';
    append_best(out, sample.book != nullptr ? &sample.book->asks : nullptr);
    out += ',';
    append_integer(
        out, sample.book != nullptr ? static_cast<std::int64_t>(sample.book->bids.size()) : 0);
    out += ',';
    append_integer(
        out, sample.book != nullptr ? static_cast<std::int64_t>(sample.book->asks.size()) : 0);
    out += sample.crossed ? ",1" : ",0";
    out += sample.gap ? ",1" : ",0";
    out += sample.clock_step ? ",1," : ",0,";
    append_integer(out, sample.last_wall_ns);
    out += ',';
    append_integer(out, sample.last_exchange_ns);
    out += '\n';
  }
}

void append_index_row(std::string& out, const IndexSecond& second) {
  append_integer(out, second.second_ns / kSecondNs);
  out += ',';
  if (second.index) {
    append_cents(out, second.index->cents);
    out += ',';
    append_six_decimals(out, second.index->cap);
    out += ',';
    append_six_decimals(out, second.index->spacing);
    out += ',';
    append_six_decimals(out, second.index->depth);
    out += ',';
    append_integer(out, second.index->points);
  } else {
    out += ",,,,";
  }
  out += ',';
  append_names(out, second.used);
  out += '\n';
}

void append_average_row(std::string& out, const SettlementAverage& average) {
  append_integer(out, average.close_ns / kSecondNs);
  out += ',';
  if (average.cents) {
    append_cents(out, *average.cents);
  }
  out += ',';
  append_integer(out, average.values);
  out += ',';
  append_names(out, average.exchanges);
  out += average.changed ? ",1\n" : ",0\n";
}

}  // namespace engine
