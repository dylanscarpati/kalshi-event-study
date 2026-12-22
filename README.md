# Reconstructing Kalshi's Bitcoin settlement price from exchange order books

Kalshi's 15-minute Bitcoin contracts settle on a 60-second average of the CF Benchmarks Bitcoin Real-Time Index (BRTI), an order-book-weighted price computed from several spot exchanges. How closely can that settlement value be reproduced from public order-book data alone, and where does the residual error come from: unobserved venues, unspecified methodology details, or timing?

## Data

| Exchange | Feed | Integrity check |
|---|---|---|
| Coinbase | Full book, then changes | Sequence numbers |
| Kraken | Top 1,000 levels, then changes | CRC32 checksum |
| Gemini | Full book, then changes | Update numbers; top-five snapshots |
| Crypto.com | Top 50 levels, then changes | Update chain |
| Bitstamp | Changes; full book each minute | None on the feed |
| Bullish | Full book, ~10 per second | Sequence ranges |
| LMAX Digital | Full book, once per second | Consecutive timestamps |

Recordings are checked daily for integrity breaks and for coverage of the measured windows (the 60 seconds before each quarter hour). The value Kalshi settled each market on is stored alongside, from Kalshi's public API. Raw data is not distributed.

## Index

The engine computes the index from the books at every whole second, following *CME CF Cryptocurrency Real Time Indices Methodology Guide*, version 17.0 (21 September 2026), sections 4 to 6:

1. Drop books that are stale, one-sided or crossed, and exchanges whose mid is more than 5% from the median.
2. Add the books up by price, cap each level's size (trimmed mean plus five winsorized standard deviations), and uncross.
3. Read the mid price at volumes *s*, 2*s*, 3*s*, ... until the ask is more than 0.5% above the mid. The spacing *s* is the peak of a kernel density of the order sizes.
4. Average those mids with exponentially falling weights.

The settlement value is the mean of the 60 one-second values up to and including the quarter hour. Where the document leaves a detail open, the reading is stated at the top of `analysis/index_reference.py`; for two of them the other reading is an option in the engine.

```bash
build/dev/engine/replay <data-dir> --index index.csv --averages averages.csv
```

## Repository

| Path | Contents |
|---|---|
| `recorder/` | Capture, file format and integrity checker, with tests against simulated exchanges; Kalshi's published settlement values |
| `engine/` | C++20 order-book reconstruction for all seven exchanges, sampled every second; integrity checks match the recorder's checker, and output is tested byte for byte against synthetic tapes. The index calculator and its 60-second averages |
| `analysis/` | Reference implementation of the index in Python, written from the provider's document; the engine must agree with it |
| `ops/` | Server deployment, health report, daily check, checksum-verified copy to a second machine, run hourly on a Mac and freeing the server's disk once copies are verified |

```bash
cmake --workflow --preset dev    # engine: build and test (CMake 3.25+, Ninja, zlib)
```

```bash
python3 -m venv .venv && .venv/bin/pip install "websockets==15.0.1" "pytest>=8,<9" "numpy>=2,<3"
.venv/bin/python -m pytest -q    # recorder and index reference
```
