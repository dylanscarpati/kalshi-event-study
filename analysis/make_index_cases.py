#!/usr/bin/env python3
"""Write made-up order books with the index the reference implementation gives for them.

    python3 analysis/make_index_cases.py           writes engine/tests/index_cases.ndjson
    python3 analysis/make_index_cases.py --check   checks that the committed file has these books,
                                                   and values equal up to rounding error

The engine's test calculates the index for the same books and must agree (engine/tests/
index_reference_test.cpp). One JSON object per line:
  {"kind":"index","books":[[bids,asks],...],"expected":{option: [value,cap,spacing,points,cents]|null}}
      bids and asks are flat lists price, size, price, size, ... in 10^-8 units, best first
  {"kind":"screen","steps":[[[state_ok,age_ns,bid,ask],...],...],"used":["10110",...]}
      one entry per exchange per step; "used" says which exchanges count

Nothing here is recorded data: the books come from a random generator with a fixed seed, using
only operations that give the same result on every machine.
"""

from __future__ import annotations

import argparse
import json
import random
import sys
from pathlib import Path

import index_reference as ref

OUT = Path(__file__).resolve().parents[1] / "engine" / "tests" / "index_cases.ndjson"
OPTIONS = {
    "consolidated/uncapped": ref.Options(),
    "each_exchange/uncapped": ref.Options(cap_scope=ref.CapScope.EACH_EXCHANGE),
    "consolidated/uncrossed": ref.Options(spacing_book=ref.SpacingBook.UNCROSSED),
    "each_exchange/uncrossed": ref.Options(
        ref.CapScope.EACH_EXCHANGE, ref.SpacingBook.UNCROSSED
    ),
}
CENT = ref.ONE // 100
MID = 58_000 * 100  # in cents


def size(rng: random.Random, tail: float) -> int:
    """A size in 10^-8 bitcoin, often small and now and then very large."""
    return 1 + int(2_000_000 / (rng.random() + tail))


def side(
    rng: random.Random,
    best: int,
    sign: int,
    levels: int,
    gap: int,
    tail: float,
    tick: int,
):
    """`levels` levels from `best` (cents) away from the other side, up to `gap` ticks apart."""
    out, price = [], (best // tick + (sign > 0)) * tick
    for _ in range(levels):
        if price <= 0:
            break
        out.append((price * CENT, size(rng, tail)))
        price += sign * tick * (1 + int(rng.random() * gap))
    return out


def random_books(
    rng: random.Random, exchanges: int, levels: int, gap: int, apart: int, tick: int = 1
):
    """`apart` is how far (cents) an exchange's mid can lie from the others': more than the
    spread makes the consolidated book cross. All prices are
    whole numbers of `tick` cents."""
    books = []
    for _ in range(exchanges):
        mid = MID + int((rng.random() - 0.5) * 2 * apart)
        half = 1 + int(rng.random() * min(gap, 500))
        n = max(1, int(levels * (0.5 + rng.random())))
        tail = (0.0001, 0.01, 0.3)[int(rng.random() * 3)]
        books.append(
            (
                side(rng, mid - half, -1, n, gap, tail, tick),
                side(rng, mid + half, 1, n, gap, tail, tick),
            )
        )
    return books


def index_books(rng: random.Random):
    # (exchanges, levels a side, widest gap between levels, distance between mids in cents, tick).
    # A gap of 20,000 cents puts the 5% and the 0.5% limits inside the book.
    shapes = [
        (1, 1, 100, 0),
        (1, 3, 1_000, 0),
        (1, 4, 1_000, 0),
        (2, 2, 100, 2_000),
        (3, 5, 5_000, 1_000),
        (7, 1, 100, 5_000),
        (1, 60, 200, 0),
        (2, 60, 20_000, 0),
        (3, 60, 20_000, 10_000),
        (4, 80, 2_000, 10_000),
        (7, 40, 1_000, 3_000),
        (7, 100, 3_000, 20_000),
        # Few different prices, so that several exchanges have a size at the same one.
        (3, 60, 2, 1_000, 500),
        (7, 60, 3, 3_000, 1_000),
    ]
    for shape in shapes:
        for _ in range(3):
            yield random_books(rng, *shape)
    # Everything the same size: no deviation, so no bandwidth.
    level = [(MID * CENT - i * CENT, ref.ONE) for i in range(1, 30)]
    yield [(level, [(2 * MID * CENT - p, q) for p, q in level])]
    # The first spacing is already beyond D.
    yield [([(57_000 * ref.ONE, ref.ONE)], [(59_000 * ref.ONE, ref.ONE)])]
    # One side holds almost nothing after uncrossing, and the spacing cannot be filled.
    yield [
        ([(57_000 * ref.ONE, 10)], [(57_001 * ref.ONE, 10**12)]),
        (
            [(58_000 * ref.ONE - i * CENT, 5 * ref.ONE) for i in range(20)],
            [(58_001 * ref.ONE, 10**12)],
        ),
    ]


def index_case(books) -> dict:
    expected = {}
    for name, options in OPTIONS.items():
        r = ref.calculate(books, options)
        expected[name] = (
            None
            if r is None
            else [r.value, r.cap / ref.ONE, r.spacing / ref.ONE, r.points, r.cents]
        )
    flat = [[[x for level in s for x in level] for s in book] for book in books]
    return {"kind": "index", "books": flat, "expected": expected}


def screen_case(rng: random.Random, exchanges: int, steps: int) -> dict:
    """Mids that wander up to about 10% apart, with books that go missing, stale or crossed."""
    screen, now = ref.Screen(), 1_795_248_000 * ref.SECOND
    offsets = [0] * exchanges
    out_steps, used = [], []
    for step in range(steps):
        time_ns = now + step * ref.SECOND
        row, books = [], []
        for i in range(exchanges):
            offsets[i] += int((rng.random() - 0.5) * 2 * 60_000)
            offsets[i] = max(-600_000, min(600_000, offsets[i]))
            fault = rng.random()
            ok = fault > 0.05
            age = int(rng.random() * 12 * ref.SECOND) if fault > 0.9 else ref.SECOND
            bid = (MID + offsets[i]) * CENT
            ask = bid + (-CENT if 0.05 < fault < 0.08 else CENT)
            row.append([int(ok), age, bid, ask])
            if ok:
                books.append(
                    ref.ExchangeBook(str(i), [(bid, 1)], [(ask, 1)], time_ns - age)
                )
        names = {b.name for b in screen.usable(books, time_ns)}
        out_steps.append(row)
        used.append("".join("1" if str(i) in names else "0" for i in range(exchanges)))
    return {"kind": "screen", "steps": out_steps, "used": used}


def build() -> list[dict]:
    rng = random.Random("index-cases")
    cases = [index_case(books) for books in index_books(rng)]
    cases += [
        screen_case(rng, 7, 150),
        screen_case(rng, 2, 100),
        screen_case(rng, 1, 20),
    ]
    return cases


def same(a, b) -> bool:
    """Equal, with floating-point numbers compared up to rounding error."""
    if isinstance(a, float) or isinstance(b, float):
        return abs(a - b) <= 1e-9 * max(1.0, abs(a))
    if isinstance(a, dict) and isinstance(b, dict):
        return a.keys() == b.keys() and all(same(a[k], b[k]) for k in a)
    if isinstance(a, list) and isinstance(b, list):
        return len(a) == len(b) and all(map(same, a, b))
    return a == b


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument(
        "--check", action="store_true", help="compare instead of writing"
    )
    args = parser.parse_args(argv)
    cases = build()
    if args.check:
        committed = [json.loads(line) for line in OUT.read_text().splitlines()]
        ok = same(cases, committed)
        print("index cases are up to date" if ok else f"{OUT.name} differs")
        return 0 if ok else 1
    lines = [json.dumps(case, separators=(",", ":")) for case in cases]
    OUT.write_text("\n".join(lines) + "\n")
    print(f"wrote {len(cases)} cases to {OUT}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
