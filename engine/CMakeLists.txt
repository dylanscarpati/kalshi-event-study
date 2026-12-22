# Settings shared by every engine target. Warnings are strict, and floating point is never
# contracted into fused multiply-adds, so arm64 (MacBook) and x86-64 (Linux) round alike.
add_library(engine_options INTERFACE)
target_compile_options(engine_options INTERFACE
  -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow
  -ffp-contract=off
  $<$<BOOL:${ENGINE_WERROR}>:-Werror>)

if(ENGINE_CLANG_TIDY)
  find_program(CLANG_TIDY_EXE NAMES clang-tidy REQUIRED)
endif()

# Applies the shared settings to one of our own targets, and clang-tidy when asked for.
function(engine_target target)
  target_link_libraries(${target} PRIVATE engine_options)
  if(ENGINE_CLANG_TIDY)
    set_target_properties(${target} PROPERTIES CXX_CLANG_TIDY "${CLANG_TIDY_EXE}")
  endif()
endfunction()

# ---------------------------------------------------------------------------------------------
# The engine library
# ---------------------------------------------------------------------------------------------
add_library(engine STATIC
  src/fixed.cpp
  src/tape.cpp
  src/book.cpp
  src/utc_time.cpp
  src/feed.cpp
  src/feeds/coinbase.cpp
  src/feeds/kraken.cpp
  src/feeds/bitstamp.cpp
  src/feeds/gemini.cpp
  src/feeds/cryptocom.cpp
  src/feeds/bullish.cpp
  src/feeds/lmax.cpp
  src/replay.cpp
  src/csv.cpp
  src/file_json.cpp
  src/index.cpp
  src/index_series.cpp)
target_include_directories(engine PUBLIC src)
target_link_libraries(engine PUBLIC simdjson::simdjson ZLIB::ZLIB)
engine_target(engine)

# The command that replays a data folder (see the comment at the top of apps/replay.cpp).
add_executable(replay apps/replay.cpp)
target_link_libraries(replay PRIVATE engine)
engine_target(replay)

# ---------------------------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------------------------
include(GoogleTest)

function(engine_test_executable target)
  add_executable(${target} ${ARGN})
  target_link_libraries(${target} PRIVATE engine engine_options GTest::gtest_main)
endfunction()

engine_test_executable(engine_tests
  tests/smoke_test.cpp
  tests/fixed_test.cpp
  tests/tape_test.cpp
  tests/book_test.cpp
  tests/feed_test.cpp
  tests/feeds_test.cpp
  tests/replay_test.cpp
  tests/golden_test.cpp
  tests/review_test.cpp
  tests/index_test.cpp
  tests/index_series_test.cpp
  tests/index_reference_test.cpp)
# The golden test reads the synthetic tapes written by tests/make_tapes.py.
# The index reference test also reads the cases written by analysis/make_index_cases.py.
target_compile_definitions(engine_tests PRIVATE
  ENGINE_TEST_TAPES="${CMAKE_CURRENT_SOURCE_DIR}/tests/tapes"
  ENGINE_TEST_INDEX_CASES="${CMAKE_CURRENT_SOURCE_DIR}/tests/index_cases.ndjson")
gtest_discover_tests(engine_tests)

# A test written before the code it tests goes in tests/red/. Those tests carry the label
# "red": the dev preset skips them, and CI fails while any remain.
file(GLOB red_sources CONFIGURE_DEPENDS tests/red/*.cpp)
if(red_sources)
  engine_test_executable(engine_red_tests ${red_sources})
  target_include_directories(engine_red_tests PRIVATE tests)
  gtest_discover_tests(engine_red_tests PROPERTIES LABELS red)
endif()

# ---------------------------------------------------------------------------------------------
# Benchmarks (release preset only): ./build/release/engine/engine_bench
# ---------------------------------------------------------------------------------------------
if(ENGINE_BENCHMARKS)
  add_executable(engine_bench bench/book_bench.cpp bench/replay_bench.cpp bench/index_bench.cpp)
  target_link_libraries(engine_bench PRIVATE engine benchmark::benchmark_main)
  target_compile_definitions(engine_bench PRIVATE
    ENGINE_TEST_TAPES="${CMAKE_CURRENT_SOURCE_DIR}/tests/tapes")
  engine_target(engine_bench)
endif()
