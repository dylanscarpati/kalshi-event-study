// The per-second output as CSV text, the same on every machine.
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "index_series.hpp"
#include "replay.hpp"

namespace engine {

// One row per second per exchange. Prices and sizes are exact decimals; times are integer
// nanoseconds since 1970 UTC; an empty side leaves its four cells empty.
inline constexpr std::string_view kCsvHeader =
    "second,feed,state,bid,bid_qty,ask,ask_qty,bid_levels,ask_levels,crossed,gap,clock_step,"
    "last_wall_ns,last_exchange_ns\n";

// Appends the rows for one second.
void append_csv_rows(std::string& out, std::int64_t second_ns, std::span<const Sample> samples);

// One row per second: the index as published (to the cent), the size cap, spacing and utilized
// depth in bitcoin, the number of points averaged, and the exchanges used, joined by "+". The
// numbers are left empty if the index could not be calculated.
inline constexpr std::string_view kIndexCsvHeader = "second,index,cap,spacing,depth,points,used\n";
void append_index_row(std::string& out, const IndexSecond& second);

// One row per quarter hour: the 60-second average in dollars (empty unless all 60 values exist),
// how many of the 60 exist, the exchanges used at every second, and whether they changed.
inline constexpr std::string_view kAverageCsvHeader = "close,average,values,exchanges,changed\n";
void append_average_row(std::string& out, const SettlementAverage& average);

}  // namespace engine
