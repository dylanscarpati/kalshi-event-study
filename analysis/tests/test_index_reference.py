"""The reference implementation of the index, against values worked out by hand. The engine's
tests (engine/tests/index_test.cpp) check the same steps with the same or similar numbers."""

import math

import index_reference as ref
import make_index_cases
import numpy as np
import pytest

ONE = ref.ONE


def levels(*rows):
    return [(round(p * ONE), round(q * ONE)) for p, q in rows]


def test_consolidate_adds_sizes_and_drops_bad_entries():
    a, b = levels((100, 1), (99, 2)), levels((99.5, 4), (99, 0.5), (0, 3), (98, 0))
    assert ref.consolidate([a, b], descending=True) == levels(
        (100, 1), (99.5, 4), (99, 2.5)
    )
    assert ref.consolidate([a, b], descending=True, cap=2 * ONE) == levels(
        (100, 1), (99.5, 2), (99, 2.5)
    )


def test_uncross_removes_the_lesser_size():
    bids = levels((102, 1), (101, 1.5), (100, 2), (99, 1))
    asks = levels((100, 3), (100.5, 1), (103, 1))
    assert ref.uncross(bids, asks) == (
        levels((100, 1.5), (99, 1)),
        levels((100.5, 1), (103, 1)),
    )


def test_sample_size():
    asks = [(p * ONE, 1.0) for p in range(1000, 1200)]
    bids = [(p * ONE, 1.0) for p in range(1000, 800, -1)]
    assert ref.sample_size(asks, bids=False) == 51  # 1050 counts
    assert ref.sample_size(bids, bids=True) == 51  # 950 counts
    narrow = [(p * ONE, 1.0) for p in range(100, 20, -1)]
    assert ref.sample_size(narrow, bids=True) == 50
    assert ref.sample_size(narrow[:30], bids=True) == 30


def test_order_size_cap():
    assert ref.order_size_cap([4, 1, 3, 2]) == pytest.approx(2.5 + 5 * math.sqrt(5 / 3))
    sizes = [*range(1, 200), 1e6]  # the working is in engine/tests/index_test.cpp
    assert ref.order_size_cap(sizes) == pytest.approx(
        100.5 + 5 * math.sqrt(665470 / 199), abs=1e-9
    )
    assert ref.order_size_cap([7]) == 7


def test_density_peak_against_a_fine_grid():
    rng = np.random.default_rng(1)
    for _ in range(20):
        samples = np.sort(rng.pareto(1.5, 200) + 0.01)
        samples = ref.winsorize(samples)
        h = 1.06 * ref.sample_deviation(samples) * 200**-0.2
        peak = ref.density_peak(samples, h)
        grid = np.linspace(samples[0], samples[-1], 5001)
        heights = ref.density(samples, h, grid)
        at_peak = ref.density(samples, h, np.array([peak]))[0]
        assert at_peak >= heights.max() * (1 - 1e-12)
        assert abs(peak - grid[heights.argmax()]) <= grid[1] - grid[0]


def test_density_peak_of_separate_and_equal_humps():
    assert ref.density_peak(np.array([0.0, 10, 10, 20]), 1) == pytest.approx(10)
    assert ref.density_peak(np.array([0.0, 0, 30, 30]), 1) == pytest.approx(0, abs=1e-7)


def test_curve_index():
    bids = levels((1000, 1), (999, 1), (900, 5))
    asks = levels((1001, 1), (1003, 1), (1100, 5))
    value, points = ref.curve_index(bids, asks, float(ONE))
    assert points == 2
    assert value / ONE == pytest.approx(1000.5 + 0.5 / (1 + math.exp(1 / 0.6)), abs=1e-9)
    # Exactly D counts; just beyond does not.
    limit = ref.curve_index(
        levels((999, 1), (995, 1)), levels((1001, 1), (1005, 1)), ONE
    )
    assert limit[1] == 2
    beyond = ref.curve_index(
        levels((999, 1), (994.99, 1)), levels((1001, 1), (1005.01, 1)), ONE
    )
    assert beyond[1] == 1
    assert ref.curve_index(levels((900, 3)), levels((1100, 3)), ONE) == (1000 * ONE, 1)
    assert ref.curve_index(levels((1000, 0.5)), levels((1001, 9)), ONE) is None


def test_worked_example():
    a = (levels((1000, 1), (999, 2)), levels((1001, 2), (1003, 1)))
    b = (levels((1000, 1), (900, 96)), levels((1003, 1), (1100, 196)))
    r = ref.calculate([a, b])
    assert r.cap / ONE == pytest.approx(50 + 5 * math.sqrt(32648 / 5))
    assert (r.spacing, r.points) == (ONE, 4)
    q = math.exp(-1 / 1.2)
    assert r.value == pytest.approx(
        1000.5 + 0.5 * (q**2 + q**3) / (1 + q + q**2 + q**3), abs=1e-9
    )


def test_screen_keeps_an_outlier_out_until_within_half_the_limit():
    def book(name, mid, age=0):
        return ref.ExchangeBook(name, levels((mid - 1, 1)), levels((mid + 1, 1)), -age)

    screen = ref.Screen()

    def used(mid, age=0):
        books = [book("a", 1000), book("b", 1000), book("c", mid, age)]
        return [b.name for b in screen.usable(books, 0)]

    assert used(1050) == ["a", "b", "c"]  # exactly 5%
    assert used(1000, age=ref.RETRIEVAL_LAG_NS + 1) == ["a", "b"]
    assert used(1000, age=ref.RETRIEVAL_LAG_NS) == ["a", "b", "c"]
    assert used(1051) == ["a", "b"]
    assert used(1025) == ["a", "b"]  # exactly half the limit: still out
    assert used(1024) == ["a", "b", "c"]
    assert used(1025) == ["a", "b", "c"]


def test_rounding_and_average():
    assert ref.to_cents(0.125 * ONE) == 13
    # 65536.635 cannot be held in binary dollars: the nearest number is below it.
    book = (levels((65536.63, 1)), levels((65536.64, 1)))
    assert ref.calculate([book]).cents == 6_553_664
    values = [5_774_800] * 60
    values[0] += 29
    assert ref.average_cents(values) == 5_774_800
    values[1] += 1  # exactly half a cent
    assert ref.average_cents(values) == 5_774_801
    with pytest.raises(ValueError):
        ref.average_cents(values[1:])


def test_the_committed_cases_are_what_the_script_writes():
    assert make_index_cases.main(["--check"]) == 0
