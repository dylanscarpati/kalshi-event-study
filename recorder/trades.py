"""Save the trades of the final minute of every settled 15-minute Bitcoin market.

Usage, on the computer that holds the recordings:
    python3 recorder/trades.py --data-dir ~/btc-data             every market not saved yet
    python3 recorder/trades.py --data-dir ~/btc-data --limit 5   only the first 5 of them

If Python on a Mac reports CERTIFICATE_VERIFY_FAILED, it cannot find the list of trusted
certificates. Name the system's list, which keeps the check on:
    SSL_CERT_FILE=/etc/ssl/cert.pem python3 recorder/trades.py --data-dir ~/btc-data

A market settles on the average of the 60 one-second index values before its close. These
trades show what people paid for the contract while that average was being formed. Kalshi's
public API serves them without an account.

The list of markets is <data-dir>/kalshi/settlements.jsonl, written by settlements.py. Each
market gets one file, <data-dir>/kalshi/trades/<day it closed>/<ticker>.jsonl.gz, with one
trade per line, oldest first, exactly as Kalshi sent it. A file appears only once it is
complete, so the script can be stopped at any time; the next run fetches what is missing.
A market nobody traded in its final minute gets an empty file.
"""

from __future__ import annotations

import argparse
import gzip
import json
import os
import sys
import time
import urllib.parse
from datetime import datetime
from pathlib import Path
from typing import Callable

from settlements import (
    PAGE_LIMIT,
    PAGE_PAUSE_S,
    Fetch,
    close_ts,
    get_json,
    http_get,
    read_stored,
    stored_path,
)

API = "https://api.elections.kalshi.com/trade-api/v2/markets/trades"
WINDOW_S = 60  # the seconds before the close that the settlement average covers
REPORT_EVERY = 50  # markets between two progress lines


def trade_time(trade: dict) -> datetime:
    """When a trade happened. Compared as a time, not as text, because the text can have
    fewer digits after the second."""
    return datetime.fromisoformat(trade["created_time"].replace("Z", "+00:00"))


def fetch_final_minute(
    market: dict, fetch: Fetch, sleep: Callable[[float], None]
) -> list[dict]:
    """A market's trades from 60 seconds before its close up to, not including, the close."""
    close = close_ts(market)
    query = {
        "ticker": market["ticker"],
        "min_ts": close - WINDOW_S,
        "max_ts": close,
        "limit": PAGE_LIMIT,
    }
    trades: list[dict] = []
    while True:
        page = get_json(f"{API}?{urllib.parse.urlencode(query)}", fetch, sleep)
        trades += page["trades"]
        sleep(PAGE_PAUSE_S)
        if not page.get("cursor"):
            break
        query["cursor"] = page["cursor"]
    # The API's limits are whole seconds; the exact edges are applied here.
    inside = [
        t for t in trades if close - WINDOW_S <= trade_time(t).timestamp() < close
    ]
    # Trades at the same instant are ordered by id, so the file is the same on every run.
    return sorted(inside, key=lambda t: (trade_time(t), t["trade_id"]))


def trades_path(data_dir: Path, market: dict) -> Path:
    day = market["close_time"][:10]
    return data_dir / "kalshi" / "trades" / day / f"{market['ticker']}.jsonl.gz"


def write_trades(path: Path, trades: list[dict]) -> None:
    """Write a temporary file, then rename it, so a file under its final name is complete."""
    path.parent.mkdir(parents=True, exist_ok=True)
    text = "".join(json.dumps(t, separators=(",", ":")) + "\n" for t in trades)
    temporary = path.with_suffix(".tmp")
    # mtime=0: gzip stores no writing time, so the same trades give the same bytes.
    temporary.write_bytes(gzip.compress(text.encode(), mtime=0))
    os.replace(temporary, path)


def pull(
    data_dir: Path,
    fetch: Fetch = http_get,
    sleep: Callable[[float], None] = time.sleep,
    limit: int | None = None,
) -> int:
    """Save every settled market that has no file yet, oldest first. Returns how many."""
    settled = stored_path(data_dir)
    markets = sorted(read_stored(settled).values(), key=close_ts)
    if not markets:
        raise RuntimeError(f"no settled markets in {settled}; run settlements.py first")
    missing = [m for m in markets if not trades_path(data_dir, m).exists()]
    print(f"{len(markets)} settled market(s), {len(missing)} without a trades file")
    missing = missing[:limit]
    total = 0
    for done, market in enumerate(missing, start=1):
        trades = fetch_final_minute(market, fetch, sleep)
        write_trades(trades_path(data_dir, market), trades)
        total += len(trades)
        if done % REPORT_EVERY == 0 or done == len(missing):
            print(f"{done} of {len(missing)} saved, {total} trades", flush=True)
    return len(missing)


def main() -> int:
    parser = argparse.ArgumentParser(description="Save final-minute Kalshi trades.")
    parser.add_argument("--data-dir", type=Path, required=True)
    parser.add_argument("--limit", type=int, help="save at most this many markets")
    args = parser.parse_args()
    try:
        pull(args.data_dir, limit=args.limit)
    except RuntimeError as error:
        print(
            f"{error}\nwhat was saved is kept; run this again to go on", file=sys.stderr
        )
        return 1
    except KeyboardInterrupt:
        print("\nstopped; run this again to go on", file=sys.stderr)
        return 130
    return 0


if __name__ == "__main__":
    sys.exit(main())
