"""Store the value Kalshi settled each 15-minute Bitcoin market on.

Usage:
    python settlements.py --data-dir /data            fetch new values, then print the report
    python settlements.py --data-dir /data --check    only print the report

Kalshi settles each KXBTC15M market on the average of 60 one-second values of the CF Benchmarks
Bitcoin Real-Time Index, and publishes that average as the market's "expiration_value". This
project rebuilds the same average from order books, so these published values are what its
results are compared with. Kalshi's public API serves them without an account.

The values are kept in <data-dir>/kalshi/settlements.jsonl, one market per line, oldest first.
Each run asks only for markets that closed since shortly before the last one stored, so it can
be run as often as wanted. The file is rewritten whole and swapped into place, so a crash never
leaves half a file.

The report shows two things a reader can check without trusting this program: every quarter
hour that has no market, and whether each market's strike equals the value the market before it
settled on (Kalshi sets the strike that way).
"""

from __future__ import annotations

import argparse
import json
import os
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
from dataclasses import dataclass, field
from datetime import datetime, timezone
from decimal import Decimal
from pathlib import Path
from typing import Callable, Iterable

API = "https://api.elections.kalshi.com/trade-api/v2/markets"
SERIES = "KXBTC15M"
RECORDING_STARTED = (
    "2026-11-22T00:00:00Z"  # the first pull asks for markets from here on
)

# What is kept of each market. Values stay exactly as Kalshi wrote them.
FIELDS = (
    "ticker",
    "event_ticker",
    "open_time",
    "close_time",
    "expiration_value",
    "floor_strike",
    "result",
    "settlement_ts",
    "status",
)

QUARTER_S = 900
PAGE_LIMIT = 1000  # markets per request, the most the API allows
PAGE_PAUSE_S = 0.25  # between requests, to stay well inside Kalshi's rate limit
ATTEMPTS = 6  # per request
MAX_WAIT_S = 60
TIMEOUT_S = 30
# A later pull starts this long before the last stored close, so a market whose value was
# published late, or corrected, is fetched again.
OVERLAP_S = 2 * 3600

# An HTTP request: takes a URL, returns (status code, response headers, body).
Fetch = Callable[[str], tuple[int, dict, bytes]]


def http_get(url: str) -> tuple[int, dict, bytes]:
    """One request to the real API. An error status is returned, not raised, so the caller
    decides what to retry. The client name says what this is and nothing about its user."""
    request = urllib.request.Request(
        url,
        headers={"User-Agent": "btc-settlement-pull/1.0", "Accept": "application/json"},
    )
    try:
        with urllib.request.urlopen(request, timeout=TIMEOUT_S) as response:
            return response.status, dict(response.headers), response.read()
    except urllib.error.HTTPError as error:  # a reply with an error status
        return error.code, dict(error.headers), error.read()


def get_json(url: str, fetch: Fetch, sleep: Callable[[float], None]) -> dict:
    """Fetch a URL, waiting and trying again when the server is busy or the network fails."""
    problem = ""
    for attempt in range(ATTEMPTS):
        wait = min(MAX_WAIT_S, 2**attempt)
        try:
            status, headers, body = fetch(url)
        except OSError as error:  # no connection, a timeout, a reset
            problem = repr(error)
        else:
            if status == 200:
                return json.loads(body)
            problem = f"HTTP {status}"
            if status != 429 and status < 500:
                break  # the request itself is refused; asking again cannot help
            asked = headers.get("Retry-After", "")
            if asked.isdigit():  # the server says how long to wait
                wait = min(MAX_WAIT_S, int(asked))
        if attempt + 1 < ATTEMPTS:
            sleep(wait)
    raise RuntimeError(f"Kalshi's API did not answer ({problem}): {url}")


def close_ts(market: dict) -> int:
    """A market's close time in seconds since 1970."""
    closed = datetime.fromisoformat(market["close_time"].replace("Z", "+00:00"))
    return int(closed.timestamp())


def kept(market: dict) -> dict:
    """The fields of a market that are stored."""
    return {name: market.get(name) for name in FIELDS}


def fetch_settled(
    since_ts: int, fetch: Fetch, sleep: Callable[[float], None]
) -> list[dict]:
    """Every settled market that closed at or after since_ts, following the API's pages."""
    markets: list[dict] = []
    cursor = ""
    while True:
        query = {
            "series_ticker": SERIES,
            "status": "settled",
            "limit": PAGE_LIMIT,
            "min_close_ts": since_ts,
        }
        if cursor:
            query["cursor"] = cursor
        page = get_json(f"{API}?{urllib.parse.urlencode(query)}", fetch, sleep)
        markets += page.get("markets", [])
        cursor = page.get("cursor") or ""
        if not cursor:
            return markets
        sleep(PAGE_PAUSE_S)


def stored_path(data_dir: Path) -> Path:
    return Path(data_dir) / "kalshi" / "settlements.jsonl"


def read_stored(path: Path) -> dict[str, dict]:
    """The stored markets by ticker; empty if nothing is stored yet."""
    if not path.exists():
        return {}
    records = (json.loads(line) for line in path.read_text().splitlines() if line)
    return {record["ticker"]: record for record in records}


def write_stored(path: Path, records: list[dict]) -> None:
    """Replace the file in one step: write a temporary file, force it to disk, then rename
    it over the old one. A reader sees the old file or the new one, never a mixture."""
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_suffix(".tmp")
    with open(temporary, "w") as out:
        for record in records:
            out.write(json.dumps(record, separators=(",", ":")) + "\n")
        out.flush()
        os.fsync(out.fileno())
    os.replace(temporary, path)


def pull(
    data_dir: Path, fetch: Fetch = http_get, sleep: Callable[[float], None] = time.sleep
) -> list[dict]:
    """Fetch the markets settled since the last pull and store them. Returns everything
    stored, oldest first."""
    path = stored_path(data_dir)
    by_ticker = read_stored(path)
    if by_ticker:
        since = max(close_ts(record) for record in by_ticker.values()) - OVERLAP_S
    else:
        began = datetime.fromisoformat(RECORDING_STARTED.replace("Z", "+00:00"))
        since = int(began.timestamp())
    for market in fetch_settled(since, fetch, sleep):
        if market.get(
            "expiration_value"
        ):  # not published yet: the next pull will find it
            by_ticker[market["ticker"]] = kept(market)
    records = sorted(by_ticker.values(), key=lambda r: (close_ts(r), r["ticker"]))
    write_stored(path, records)
    return records


@dataclass
class Report:
    markets: int = 0
    first_close: str = ""
    last_close: str = ""
    missing: list[str] = field(default_factory=list)  # quarter hours with no market
    strikes_checked: int = 0  # pairs of consecutive markets
    strike_breaks: list[str] = field(
        default_factory=list
    )  # tickers whose strike is off


def report(records: Iterable[dict]) -> Report:
    """What the stored values show. Two consecutive markets are checked against each other:
    the later one's strike must equal the value the earlier one settled on."""
    ordered = sorted(records, key=close_ts)
    result = Report(markets=len(ordered))
    if not ordered:
        return result
    result.first_close = ordered[0]["close_time"]
    result.last_close = ordered[-1]["close_time"]
    for earlier, later in zip(ordered, ordered[1:]):
        gap = close_ts(later) - close_ts(earlier)
        if gap == QUARTER_S:
            result.strikes_checked += 1
            # Decimal, because Kalshi writes "60079.20" in one place and 60079.2 in the other.
            if Decimal(str(later["floor_strike"])) != Decimal(
                earlier["expiration_value"]
            ):
                result.strike_breaks.append(later["ticker"])
        for missed in range(close_ts(earlier) + QUARTER_S, close_ts(later), QUARTER_S):
            stamp = datetime.fromtimestamp(missed, timezone.utc)
            result.missing.append(stamp.strftime("%Y-%m-%dT%H:%M:%SZ"))
    return result


def print_report(result: Report) -> None:
    print(f"{result.markets} settlement value(s) stored")
    if not result.markets:
        return
    print(f"closing from {result.first_close} to {result.last_close}")
    print(f"quarter hours with no market: {len(result.missing)}")
    for stamp in result.missing[:20]:
        print(f"  {stamp}")
    if len(result.missing) > 20:
        print("  ... more not shown")
    print(
        f"strikes equal to the previous value: "
        f"{result.strikes_checked - len(result.strike_breaks)} of {result.strikes_checked}"
    )
    for ticker in result.strike_breaks[:20]:
        print(f"  strike differs: {ticker}")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Store Kalshi's settlement values.")
    parser.add_argument("--data-dir", type=Path, default=Path("/data"))
    parser.add_argument("--check", action="store_true", help="only print the report")
    args = parser.parse_args(argv)
    if args.check:
        records = list(read_stored(stored_path(args.data_dir)).values())
    else:
        records = pull(args.data_dir, fetch=http_get, sleep=time.sleep)
    result = report(records)
    print_report(result)
    return 1 if result.strike_breaks else 0


if __name__ == "__main__":
    sys.exit(main())
