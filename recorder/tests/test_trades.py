"""Tests for the final-minute trade download, against a pretend Kalshi API."""

from __future__ import annotations

import gzip
import json
import urllib.parse

import pytest
import settlements
import trades

CLOSE = "2026-11-22T00:15:00Z"
NEXT_CLOSE = "2026-11-22T00:30:00Z"


def market(ticker: str, close_time: str = CLOSE) -> dict:
    return {"ticker": ticker, "close_time": close_time, "expiration_value": "60000.50"}


def trade(trade_id: str, created_time: str) -> dict:
    return {
        "trade_id": trade_id,
        "created_time": created_time,
        "yes_price_dollars": "0.8500",
        "count_fp": "1.42",
        "taker_side": "yes",
    }


class PretendKalshi:
    """Answers trade requests as the real API does: newest first, in pages."""

    def __init__(self, by_ticker: dict[str, list[dict]], page_size: int = 1000):
        self.by_ticker = by_ticker
        self.page_size = page_size
        self.requests: list[dict] = []
        self.refuse: str | None = None  # a ticker whose requests fail

    def __call__(self, url: str) -> tuple[int, dict, bytes]:
        query = dict(urllib.parse.parse_qsl(urllib.parse.urlsplit(url).query))
        self.requests.append(query)
        if query["ticker"] == self.refuse:
            return 400, {}, b"{}"
        newest_first = self.by_ticker.get(query["ticker"], [])[::-1]
        start = int(query.get("cursor", "0"))
        end = start + self.page_size
        more = end < len(newest_first)
        body = {"trades": newest_first[start:end], "cursor": str(end) if more else ""}
        return 200, {}, json.dumps(body).encode()


def no_sleep(seconds: float) -> None:
    pass


def store_markets(tmp_path, *markets: dict) -> None:
    settlements.write_stored(settlements.stored_path(tmp_path), list(markets))


def saved(tmp_path, ticker: str, day: str = "2026-11-22") -> list[dict]:
    path = tmp_path / "kalshi" / "trades" / day / f"{ticker}.jsonl.gz"
    with gzip.open(path, "rt") as lines:
        return [json.loads(line) for line in lines]


def test_only_the_final_minute_is_saved_and_trades_are_unchanged(tmp_path):
    inside = [
        trade("b", "2026-11-22T00:14:00Z"),  # the first instant of the minute
        trade("c", "2026-11-22T00:14:59.999999Z"),
    ]
    outside = [
        trade("a", "2026-11-22T00:13:59.999999Z"),
        trade("d", "2026-11-22T00:15:00Z"),  # the close itself
    ]
    store_markets(tmp_path, market("M1"))
    kalshi = PretendKalshi({"M1": [outside[0], *inside, outside[1]]})
    trades.pull(tmp_path, fetch=kalshi, sleep=no_sleep)
    assert saved(tmp_path, "M1") == inside


def test_trades_are_sorted_by_time_even_when_the_fraction_is_shortened(tmp_path):
    # As text, "00:14:05.5Z" sorts before "00:14:05Z"; as times it is the other way round.
    in_order = [
        trade("x", "2026-11-22T00:14:05Z"),
        trade("y", "2026-11-22T00:14:05.5Z"),
        trade("z", "2026-11-22T00:14:05.51Z"),
    ]
    store_markets(tmp_path, market("M1"))
    kalshi = PretendKalshi({"M1": [in_order[1], in_order[2], in_order[0]]})
    trades.pull(tmp_path, fetch=kalshi, sleep=no_sleep)
    assert saved(tmp_path, "M1") == in_order


def test_every_page_is_fetched(tmp_path):
    every = [trade(str(i), f"2026-11-22T00:14:{i:02d}Z") for i in range(7)]
    store_markets(tmp_path, market("M1"))
    kalshi = PretendKalshi({"M1": every}, page_size=3)
    trades.pull(tmp_path, fetch=kalshi, sleep=no_sleep)
    assert saved(tmp_path, "M1") == every
    assert [q.get("cursor") for q in kalshi.requests] == [None, "3", "6"]


def test_a_second_run_only_fetches_markets_not_saved_yet(tmp_path):
    store_markets(tmp_path, market("M1"))
    kalshi = PretendKalshi({"M1": [trade("a", "2026-11-22T00:14:30Z")]})
    trades.pull(tmp_path, fetch=kalshi, sleep=no_sleep)
    store_markets(tmp_path, market("M1"), market("M2", NEXT_CLOSE))
    trades.pull(tmp_path, fetch=kalshi, sleep=no_sleep)
    assert [q["ticker"] for q in kalshi.requests] == ["M1", "M2"]


def test_a_market_without_trades_gets_an_empty_file(tmp_path):
    store_markets(tmp_path, market("M1"))
    trades.pull(tmp_path, fetch=PretendKalshi({}), sleep=no_sleep)
    assert saved(tmp_path, "M1") == []


def test_a_failed_market_leaves_no_file_and_the_next_run_fetches_it(tmp_path):
    store_markets(tmp_path, market("M1"), market("M2", NEXT_CLOSE))
    kalshi = PretendKalshi({"M2": [trade("a", "2026-11-22T00:29:30Z")]})
    kalshi.refuse = "M2"
    with pytest.raises(RuntimeError):
        trades.pull(tmp_path, fetch=kalshi, sleep=no_sleep)
    files = [p.name for p in (tmp_path / "kalshi" / "trades").rglob("*") if p.is_file()]
    assert files == ["M1.jsonl.gz"]
    kalshi.refuse = None
    trades.pull(tmp_path, fetch=kalshi, sleep=no_sleep)
    assert len(saved(tmp_path, "M2")) == 1


def test_a_missing_settlement_file_is_explained(tmp_path):
    with pytest.raises(RuntimeError, match="settlements.jsonl"):
        trades.pull(tmp_path, fetch=PretendKalshi({}), sleep=no_sleep)
