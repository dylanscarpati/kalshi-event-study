"""Tests for settlements.py. No test touches the network: the HTTP call is a function passed
in, and here it is a pretend Kalshi that serves a made-up list of markets."""

from __future__ import annotations

import json
from datetime import datetime, timedelta, timezone
from decimal import Decimal
from urllib.parse import parse_qs, urlparse

import pytest

import settlements

T0 = datetime(2026, 11, 22, 1, 0, tzinfo=timezone.utc)  # a quarter hour


def market(n: int, value: str, strike: str | float, **changes) -> dict:
    """The market closing n quarter hours after T0, as Kalshi's API returns it (plus fields
    the script does not keep)."""
    close = T0 + timedelta(minutes=15 * n)
    record = {
        "ticker": f"KXBTC15M-{close:%y%b%d%H%M}".upper() + f"-{close:%M}",
        "event_ticker": f"KXBTC15M-{close:%y%b%d%H%M}".upper(),
        "open_time": (close - timedelta(minutes=15)).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "close_time": close.strftime("%Y-%m-%dT%H:%M:%SZ"),
        "expiration_value": value,
        "floor_strike": strike,
        "result": "yes" if Decimal(value) >= Decimal(str(strike)) else "no",
        "settlement_ts": (close + timedelta(seconds=6)).strftime(
            "%Y-%m-%dT%H:%M:%S.%fZ"
        ),
        "status": "finalized",
        "title": "not kept",
        "volume_fp": "123.45",
    }
    record.update(changes)
    return record


def chain(count: int, start: int = 0) -> list[dict]:
    """`count` consecutive markets whose strikes follow from the previous value."""
    values = [f"{60000 + 10 * n}.50" for n in range(start - 1, start + count)]
    return [market(start + i, values[i + 1], float(values[i])) for i in range(count)]


class PretendKalshi:
    """Serves markets newest first, a page at a time, as the real API does."""

    def __init__(self, markets: list[dict], page_size: int = 1000):
        self.markets = markets
        self.page_size = page_size
        self.requests: list[dict] = []
        self.failures: list[tuple[int, dict]] = []  # (status, headers) to answer first

    def __call__(self, url: str):
        assert url.startswith(settlements.API + "?")
        query = {k: v[0] for k, v in parse_qs(urlparse(url).query).items()}
        self.requests.append(query)
        if self.failures:
            status, headers = self.failures.pop(0)
            return status, headers, b"{}"
        assert query["series_ticker"] == "KXBTC15M" and query["status"] == "settled"
        since = int(query["min_close_ts"])
        newest_first = sorted(
            (m for m in self.markets if settlements.close_ts(m) >= since),
            key=settlements.close_ts,
            reverse=True,
        )
        start = int(query.get("cursor", "0"))
        page = newest_first[start : start + self.page_size]
        more = start + self.page_size < len(newest_first)
        body = {"markets": page, "cursor": str(start + self.page_size) if more else ""}
        return 200, {}, json.dumps(body).encode()


def no_sleep(seconds: float) -> None:
    pass


def stored(tmp_path) -> list[dict]:
    path = tmp_path / "kalshi" / "settlements.jsonl"
    return [json.loads(line) for line in path.read_text().splitlines()]


def test_pull_stores_each_market_once_oldest_first_with_only_the_kept_fields(tmp_path):
    kalshi = PretendKalshi(chain(5))
    records = settlements.pull(tmp_path, fetch=kalshi, sleep=no_sleep)
    assert [r["close_time"] for r in records] == sorted(
        r["close_time"] for r in records
    )
    assert stored(tmp_path) == records
    assert len(records) == 5
    assert set(records[0]) == set(settlements.FIELDS)
    assert records[0]["expiration_value"] == "60000.50"  # the exact text, never a float


def test_pull_follows_the_cursor_through_every_page(tmp_path):
    kalshi = PretendKalshi(chain(7), page_size=3)
    records = settlements.pull(tmp_path, fetch=kalshi, sleep=no_sleep)
    assert len(records) == 7
    assert [q.get("cursor") for q in kalshi.requests] == [None, "3", "6"]


def test_a_first_pull_starts_where_the_recording_began(tmp_path):
    kalshi = PretendKalshi(chain(2))
    settlements.pull(tmp_path, fetch=kalshi, sleep=no_sleep)
    began = datetime.fromisoformat(settlements.RECORDING_STARTED.replace("Z", "+00:00"))
    assert int(kalshi.requests[0]["min_close_ts"]) == int(began.timestamp())


def test_a_later_pull_asks_only_for_recent_markets_and_keeps_the_old_ones(tmp_path):
    settlements.pull(tmp_path, fetch=PretendKalshi(chain(20)), sleep=no_sleep)
    later = PretendKalshi(chain(24))
    records = settlements.pull(tmp_path, fetch=later, sleep=no_sleep)
    assert len(records) == 24 and len(stored(tmp_path)) == 24
    last_stored_close = settlements.close_ts(chain(20)[-1])
    assert (
        int(later.requests[0]["min_close_ts"])
        == last_stored_close - settlements.OVERLAP_S
    )


def test_a_market_seen_again_replaces_its_stored_line(tmp_path):
    first = chain(3)
    settlements.pull(tmp_path, fetch=PretendKalshi(first), sleep=no_sleep)
    corrected = [dict(m) for m in first]
    corrected[2]["expiration_value"] = "61111.11"
    records = settlements.pull(tmp_path, fetch=PretendKalshi(corrected), sleep=no_sleep)
    assert len(records) == 3
    assert records[2]["expiration_value"] == "61111.11"


def test_a_market_without_a_value_yet_is_left_for_the_next_pull(tmp_path):
    markets = chain(3)
    markets[2]["expiration_value"] = ""
    records = settlements.pull(tmp_path, fetch=PretendKalshi(markets), sleep=no_sleep)
    assert len(records) == 2


def test_waits_and_retries_when_told_to_slow_down(tmp_path):
    kalshi = PretendKalshi(chain(2))
    kalshi.failures = [(429, {"Retry-After": "7"}), (503, {})]
    waits: list[float] = []
    records = settlements.pull(tmp_path, fetch=kalshi, sleep=waits.append)
    assert len(records) == 2
    assert waits[0] == 7  # what the server asked for
    assert waits[1] > 0  # a wait of its own choosing after the 503


def test_gives_up_after_repeated_failures_and_leaves_the_file_alone(tmp_path):
    settlements.pull(tmp_path, fetch=PretendKalshi(chain(3)), sleep=no_sleep)
    before = (tmp_path / "kalshi" / "settlements.jsonl").read_bytes()
    broken = PretendKalshi(chain(5))
    broken.failures = [(500, {})] * 50
    with pytest.raises(RuntimeError):
        settlements.pull(tmp_path, fetch=broken, sleep=no_sleep)
    assert (tmp_path / "kalshi" / "settlements.jsonl").read_bytes() == before


def test_a_refusal_is_not_retried(tmp_path):
    kalshi = PretendKalshi(chain(2))
    kalshi.failures = [(403, {})]
    with pytest.raises(RuntimeError):
        settlements.pull(tmp_path, fetch=kalshi, sleep=no_sleep)
    assert len(kalshi.requests) == 1


def test_a_network_error_is_retried(tmp_path):
    kalshi = PretendKalshi(chain(2))
    calls = {"n": 0}

    def flaky(url: str):
        calls["n"] += 1
        if calls["n"] == 1:
            raise OSError("connection reset")
        return kalshi(url)

    assert len(settlements.pull(tmp_path, fetch=flaky, sleep=no_sleep)) == 2


def test_the_file_is_replaced_whole_and_no_temporary_file_is_left(tmp_path):
    settlements.pull(tmp_path, fetch=PretendKalshi(chain(4)), sleep=no_sleep)
    assert sorted(p.name for p in (tmp_path / "kalshi").iterdir()) == [
        "settlements.jsonl"
    ]


def test_report_counts_a_clean_chain(tmp_path):
    report = settlements.report(settlements.kept(m) for m in chain(6))
    assert report.markets == 6
    assert report.missing == []
    assert report.strikes_checked == 5 and report.strike_breaks == []


def test_report_lists_a_missing_quarter_hour_and_does_not_check_across_it():
    markets = [m for i, m in enumerate(chain(6)) if i != 3]
    report = settlements.report(settlements.kept(m) for m in markets)
    assert report.missing == ["2026-11-22T01:45:00Z"]
    assert report.strikes_checked == 3  # 0-1, 1-2 and 4-5; not 2-4
    assert report.strike_breaks == []


def test_report_finds_a_strike_that_does_not_follow_from_the_previous_value():
    markets = chain(4)
    markets[2]["floor_strike"] = 12345.67
    report = settlements.report(settlements.kept(m) for m in markets)
    assert report.strike_breaks == [markets[2]["ticker"]]


def test_strikes_are_compared_as_decimals_not_text():
    # Kalshi writes the value as "60079.20" and the next strike as the number 60079.2.
    markets = [market(0, "60079.20", 60000.0), market(1, "60100.00", 60079.2)]
    assert settlements.report(settlements.kept(m) for m in markets).strike_breaks == []


def test_main_prints_the_report_and_succeeds(tmp_path, capsys, monkeypatch):
    monkeypatch.setattr(settlements, "http_get", PretendKalshi(chain(3)))
    monkeypatch.setattr(settlements.time, "sleep", no_sleep)
    assert settlements.main(["--data-dir", str(tmp_path)]) == 0
    out = capsys.readouterr().out
    assert "3 settlement value(s)" in out
    assert settlements.main(["--data-dir", str(tmp_path), "--check"]) == 0
