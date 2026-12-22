"""Reference implementation of the index the engine computes, for testing the engine.

Source: "CME CF Cryptocurrency Real Time Indices Methodology Guide", version 17.0, 21 September
2026. Section and equation numbers below refer to it. The code follows the document's equations
one by one and favours clarity over speed; engine/src/index.cpp must agree with it.

Prices and sizes are whole numbers of 10^-8 units, as in the engine. Sizes become floating point
only where the method takes averages.

Where the document leaves a detail open, the reading used here is:
  - the size cap applies to a price level of the consolidated book, after the exchanges' sizes at
    that price are added up (4.1.1 step 2); CapScope.EACH_EXCHANGE is the other reading;
  - the spacing uses the same uncapped, not yet uncrossed sizes as the cap, because 4.1.4 writes
    them with the same symbols (Eq. 4c and 6b); SpacingBook.UNCROSSED is the other reading;
  - the density's peak (Eq. 6j) is its exact global maximum;
  - if the mid spread never exceeds D, the utilized depth is the last multiple of the spacing
    that both sides can fill (Eq. 2 needs a next point, which does not exist there);
  - a book whose best bid equals its best ask counts as crossed (5.2.1), as 4.1.1 step 2a treats
    the consolidated book;
  - the median in 5.3 is over the exchanges that passed 5.1 and 5.2;
  - the Retrieval Time (section 3) is when the latest message of any kind arrived on the exchange's
    connection, a heartbeat included: that is the last moment the book was known to be valid.
"""

from __future__ import annotations

import enum
import math
from collections.abc import Iterable, Sequence
from dataclasses import dataclass, field

import numpy as np

ONE = 100_000_000  # the value 1.0, as kFixedOne in engine/src/fixed.hpp
SECOND = 10**9

# The two limits are whole numbers so that they can be tested exactly: in binary, 1.05 - 1 > 0.05.
DEVIATION_PER_MILLE = 5  # D = 0.5%, section 6.2
ERRONEOUS_PERCENT = 5  # Potentially Erroneous Data Parameter, section 6.2
RETRIEVAL_LAG_NS = 10 * SECOND  # Retrieval Lag Threshold, section 6.2
TARGET_LEVELS = 100  # tau, section 6.1
LAMBDA_SHARE = 0.3  # lambda = 1 / (0.3 v_T), section 6.1
WINDOW = 60  # one-second values in a settlement average

# A cumulative size counts as reaching a volume if it is short of it by no more than this share,
# so that rounding in 100 * (total / 100) cannot lose the last point of a curve.
REACH_TOLERANCE = 1e-12
# The density's first search grid, in bandwidths.
PEAK_STEP = 0.125

Levels = Sequence[tuple[int, int]]  # (price, size), best price first


class CapScope(enum.Enum):
    CONSOLIDATED = "consolidated"
    EACH_EXCHANGE = "each_exchange"


class SpacingBook(enum.Enum):
    UNCAPPED = "uncapped"
    UNCROSSED = "uncrossed"


@dataclass(frozen=True)
class Options:
    cap_scope: CapScope = CapScope.CONSOLIDATED
    spacing_book: SpacingBook = SpacingBook.UNCAPPED


@dataclass(frozen=True)
class IndexValue:
    value: float  # dollars, unrounded
    cents: int  # the value as published
    cap: float  # C_T, in 10^-8 units, as are the next two
    spacing: float  # s_T
    depth: float  # v_T
    points: int  # v_T / s_T


# ---------------------------------------------------------------------------------------------
# 4.1.1 steps 1 and 2: the consolidated book
# ---------------------------------------------------------------------------------------------


def consolidate(
    sides: Iterable[Levels], descending: bool, cap: float | None = None
) -> list[tuple[int, float]]:
    """Adds up the sizes at each price over the exchanges, best price first. With a cap, each
    exchange's size is limited before it is added (CapScope.EACH_EXCHANGE)."""
    total: dict[int, float] = {}
    for levels in sides:
        for price, size in levels:
            if price <= 0 or size <= 0:  # 5.2.2
                continue
            entering = float(size) if cap is None else min(float(size), cap)
            total[price] = total.get(price, 0.0) + entering
    return sorted(total.items(), reverse=descending)


def uncross(
    bids: list[tuple[int, float]], asks: list[tuple[int, float]]
) -> tuple[list[tuple[int, float]], list[tuple[int, float]]]:
    """4.1.1 step 2a."""
    bids, asks = list(bids), list(asks)
    i = j = 0
    while i < len(bids) and j < len(asks) and bids[i][0] >= asks[j][0]:
        lesser = min(bids[i][1], asks[j][1])
        bids[i] = (bids[i][0], bids[i][1] - lesser)
        asks[j] = (asks[j][0], asks[j][1] - lesser)
        i += bids[i][1] == 0
        j += asks[j][1] == 0
    return bids[i:], asks[j:]


# ---------------------------------------------------------------------------------------------
# 4.1.3: the dynamic order size cap
# ---------------------------------------------------------------------------------------------


def sample_size(levels: Sequence[tuple[int, float]], bids: bool) -> int:
    """Eq. 4a and 4b: how many of the best levels count as samples."""
    best = levels[0][0]
    if bids:
        within = sum(1 for price, _ in levels if 100 * price >= 95 * best)
    else:
        within = sum(1 for price, _ in levels if 100 * price <= 105 * best)
    return max(within, min(len(levels), 50))


def winsorize(ordered: np.ndarray) -> np.ndarray:
    """Eq. 4d and 4f (and 6c, 6d), for sizes in ascending order."""
    n = len(ordered)
    k = n // 100
    out = ordered.copy()
    out[:k] = ordered[k]
    out[n - k :] = ordered[n - k - 1]
    return out


def sample_deviation(values: np.ndarray) -> float:
    """Eq. 4g and 4h. One sample has no deviation."""
    if len(values) < 2:
        return 0.0
    mean = math.fsum(values) / len(values)
    return math.sqrt(math.fsum((values - mean) ** 2) / (len(values) - 1))


def order_size_cap(sizes: Iterable[float]) -> float:
    """Eq. 4c to 5."""
    ordered = np.sort(np.array(list(sizes), dtype=np.float64))
    n = len(ordered)
    k = n // 100
    trimmed_mean = math.fsum(ordered[k : n - k]) / (n - 2 * k)
    return trimmed_mean + 5 * sample_deviation(winsorize(ordered))


# ---------------------------------------------------------------------------------------------
# 4.1.4: the dynamic spacing
# ---------------------------------------------------------------------------------------------


def density(samples: np.ndarray, h: float, at: np.ndarray) -> np.ndarray:
    """Eq. 6h and 6i without the constant factor, which does not move the peak."""
    out = np.empty(len(at))
    for first in range(0, len(at), 64):
        x = at[first : first + 64]
        out[first : first + 64] = np.exp(
            -0.5 * ((x[:, None] - samples[None, :]) / h) ** 2
        ).sum(axis=1)
    return out


def density_peak(samples: np.ndarray, h: float) -> float:
    """Eq. 6j: the size where the density is highest, to rounding error.

    At a maximum x* the density satisfies f(x* + d h) >= f(x*) exp(-d^2 / 2) (Jensen's inequality;
    the first-order term vanishes at a maximum). So on a grid of step PEAK_STEP * h the global
    maximum can only lie in a cell with an end at least exp(-PEAK_STEP^2 / 8) times as high as
    the highest grid point. Each such cell where the slope changes from up to down is searched
    by bisection."""
    low, high = float(samples[0]), float(samples[-1])
    cells = max(1, math.ceil((high - low) / (PEAK_STEP * h)))
    grid = low + (high - low) * np.arange(cells + 1) / cells
    heights = density(samples, h, grid)
    least = heights.max() * math.exp(-(PEAK_STEP**2) / 8)

    def slope(x: float) -> float:
        u = (samples - x) / h
        return float(np.sum(u * np.exp(-0.5 * u * u)))

    best_x, best_height = low, -1.0
    for i in range(cells):
        if max(heights[i], heights[i + 1]) < least:
            continue
        a, b = float(grid[i]), float(grid[i + 1])
        if not (slope(a) >= 0 >= slope(b)):
            continue
        while True:
            middle = 0.5 * (a + b)
            if not a < middle < b:
                break
            if slope(middle) > 0:
                a = middle
            else:
                b = middle
        height = float(density(samples, h, np.array([a]))[0])
        # Two peaks of the same height: the smaller size. The margin is far above rounding error.
        if height > best_height * (1 + 1e-12):
            best_x, best_height = a, height
    return best_x


def dynamic_spacing(
    bids: Sequence[tuple[int, float]],
    asks: Sequence[tuple[int, float]],
    n_bids: int,
    n_asks: int,
) -> float:
    """Eq. 6a to 7."""
    by_level = (
        min(math.fsum(q for _, q in bids), math.fsum(q for _, q in asks))
        / TARGET_LEVELS
    )
    bid_sizes = [q for _, q in bids[:n_bids]]
    ask_sizes = [q for _, q in asks[:n_asks]]
    side = bid_sizes if math.fsum(bid_sizes) < math.fsum(ask_sizes) else ask_sizes
    ordered = np.sort(np.array(side, dtype=np.float64))
    n = len(ordered)
    if n < 4:
        by_density = float(ordered[0])
    else:
        winsorized = winsorize(ordered)
        h = 1.06 * sample_deviation(winsorized) * n ** (-1 / 5)
        # Equal sizes give no bandwidth; the density's limit has its peak at that size.
        by_density = density_peak(winsorized, h) if h > 0 else float(winsorized[0])
    return min(by_level, by_density)


# ---------------------------------------------------------------------------------------------
# 4.1.2: the price-volume curves and the index
# ---------------------------------------------------------------------------------------------


def curve_index(
    bids: Sequence[tuple[int, float]], asks: Sequence[tuple[int, float]], s: float
) -> tuple[float, int] | None:
    """Eq. 1a to 3 on the capped and uncrossed book: the index in 10^-8 dollars and v_T / s. Nothing if
    a side cannot fill even one spacing."""
    if not bids or not asks:
        return None
    bid_prices = np.array([p for p, _ in bids], dtype=np.float64)
    ask_prices = np.array([p for p, _ in asks], dtype=np.float64)
    bid_total = np.cumsum([q for _, q in bids])
    ask_total = np.cumsum([q for _, q in asks])
    fillable = min(bid_total[-1], ask_total[-1])
    v = np.arange(1, int(fillable / s) + 3) * s * (1 - REACH_TOLERANCE)
    v = v[v <= fillable]
    if len(v) == 0:
        return None
    bid_pv = bid_prices[np.searchsorted(bid_total, v, side="left")]
    ask_pv = ask_prices[np.searchsorted(ask_total, v, side="left")]
    mid_pv = (ask_pv + bid_pv) / 2
    # midSV <= D, where midSV = ask / mid - 1 = (ask - bid) / (ask + bid).
    within = 1000 * (ask_pv - bid_pv) <= DEVIATION_PER_MILLE * (ask_pv + bid_pv)
    # ask_pv never falls and bid_pv never rises with v, so midSV never falls: the points within
    # D come first, and the last of them is v_T.
    points = max(int(np.count_nonzero(within)), 1)
    # lambda v = v / (0.3 v_T) = i / (0.3 points) at the i-th point.
    weights = np.exp(-np.arange(1, points + 1) / (LAMBDA_SHARE * points))
    # Averaging the distances from the first mid keeps the result exact when all mids are equal.
    distance = mid_pv[:points] - mid_pv[0]
    value = float(mid_pv[0] + math.fsum(weights * distance) / math.fsum(weights))
    return value, points


def calculate(
    books: Sequence[tuple[Levels, Levels]], options: Options = Options()
) -> IndexValue | None:
    """Section 4.1 for the (bids, asks) of the exchanges that passed the filters."""
    raw_bids = consolidate((b for b, _ in books), descending=True)
    raw_asks = consolidate((a for _, a in books), descending=False)
    if not raw_bids or not raw_asks:
        return None
    n_bids = sample_size(raw_bids, bids=True)
    n_asks = sample_size(raw_asks, bids=False)
    cap = order_size_cap(
        [q for _, q in raw_bids[:n_bids]] + [q for _, q in raw_asks[:n_asks]]
    )
    if options.cap_scope is CapScope.CONSOLIDATED:
        bids = [(p, min(q, cap)) for p, q in raw_bids]
        asks = [(p, min(q, cap)) for p, q in raw_asks]
    else:
        bids = consolidate((b for b, _ in books), descending=True, cap=cap)
        asks = consolidate((a for _, a in books), descending=False, cap=cap)
    bids, asks = uncross(bids, asks)
    if not bids or not asks:
        return None
    if options.spacing_book is SpacingBook.UNCAPPED:
        s = dynamic_spacing(raw_bids, raw_asks, n_bids, n_asks)
    else:
        s = dynamic_spacing(
            bids, asks, sample_size(bids, bids=True), sample_size(asks, bids=False)
        )
    result = curve_index(bids, asks, s)
    if result is None:
        return None
    value, points = result
    return IndexValue(value / ONE, to_cents(value), cap, s, points * s, points)


# ---------------------------------------------------------------------------------------------
# Section 5: which exchanges count
# ---------------------------------------------------------------------------------------------


@dataclass(frozen=True)
class ExchangeBook:
    name: str
    bids: Levels
    asks: Levels
    retrieved_ns: int  # Retrieval Time


@dataclass
class Screen:
    """Applies 5.1 to 5.3. Exchanges dropped by 5.3 stay out until they are back within half the
    limit, so one Screen must see every calculation time in order."""

    dropped: set[str] = field(default_factory=set)

    def usable(
        self, books: Sequence[ExchangeBook], time_ns: int
    ) -> list[ExchangeBook]:
        valid = []
        for book in books:
            if time_ns - book.retrieved_ns > RETRIEVAL_LAG_NS:  # 5.1
                continue
            bids = [(p, q) for p, q in book.bids if p > 0 and q > 0]  # 5.2.2
            asks = [(p, q) for p, q in book.asks if p > 0 and q > 0]
            if not bids or not asks or bids[0][0] >= asks[0][0]:  # 5.2.1
                continue
            valid.append(ExchangeBook(book.name, bids, asks, book.retrieved_ns))
        if not valid:
            return []
        # Four times each mid, so that the median of an even number is a whole number too.
        mids = [2 * (b.bids[0][0] + b.asks[0][0]) for b in valid]
        ordered = sorted(mids)
        half = len(ordered) // 2
        median = (
            ordered[half]
            if len(ordered) % 2
            else (ordered[half - 1] + ordered[half]) // 2
        )
        used = []
        for book, mid in zip(valid, mids):  # 5.3
            off, limit = 100 * abs(mid - median), ERRONEOUS_PERCENT * median
            # Out if beyond the limit; once out, back only when within half of it.
            out = 2 * off >= limit if book.name in self.dropped else off > limit
            if out:
                self.dropped.add(book.name)
            else:
                self.dropped.discard(book.name)
                used.append(book)
        return used


# ---------------------------------------------------------------------------------------------
# Rounding and the settlement average
# ---------------------------------------------------------------------------------------------


def to_cents(value: float) -> int:
    """The index as published: to 0.01 U.S. dollars (section 7), halves up. Takes 10^-8 dollars,
    where half a cent is a whole number, so that a half is seen exactly."""
    return math.floor(value / 1_000_000 + 0.5)


def average_cents(cents: Sequence[int]) -> int:
    """Kalshi's settlement value: the average of the 60 published values, to the cent, halves
    up. Whole-number arithmetic, so it is exact."""
    if len(cents) != WINDOW:
        raise ValueError(f"{len(cents)} values, {WINDOW} needed")
    return (2 * sum(cents) + WINDOW) // (2 * WINDOW)
