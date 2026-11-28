"""Tests for the settings of each exchange in feeds.py. Nothing here uses the network."""

import json
import re

import pytest

from feeds import FEEDS


def test_every_exchange_that_was_verified_is_present():
    assert set(FEEDS) == {
        "coinbase", "kraken", "bitstamp", "gemini", "cryptocom", "bullish", "lmax"
    }


def test_no_two_exchanges_reconnect_at_the_same_moment():
    offsets = [feed.reconnect_offset_s for feed in FEEDS.values()]
    assert len(set(offsets)) == len(offsets)


def test_lmax_is_never_pinged_more_than_once_every_30_seconds():
    # LMAX closes the connection (code 1008) if a client pings more often.
    ping = FEEDS["lmax"].ping_interval_s
    assert ping is None or ping >= 30


def test_bullish_keeps_pinging_so_a_quiet_line_is_not_cut_after_100_seconds():
    assert FEEDS["bullish"].ping_interval_s is not None
    assert FEEDS["bullish"].ping_interval_s < 100


@pytest.mark.parametrize("name", sorted(FEEDS))
def test_settings_are_sound(name):
    feed = FEEDS[name]
    assert feed.name == name
    assert re.fullmatch(r"[a-z0-9]+", name)  # safe as a folder and file name
    assert feed.url.startswith("wss://")  # always encrypted
    assert feed.subscribe, "a feed must subscribe to something"
    for text in feed.subscribe:
        json.loads(text)  # each subscribe message is valid JSON
    assert 0 <= feed.reconnect_offset_s < 3600
    assert feed.stale_after_s >= 3


@pytest.mark.parametrize("name", sorted(FEEDS))
def test_planned_reconnects_stay_clear_of_the_measured_minutes(name):
    # Kalshi averages the 60 seconds before each quarter hour. A reconnect takes
    # a few seconds, so it must start well away from those minutes.
    seconds_into_quarter = FEEDS[name].reconnect_offset_s % 900
    assert 60 <= seconds_into_quarter <= 900 - 180


def test_cryptocom_answers_its_heartbeat_with_the_same_id():
    reply = FEEDS["cryptocom"].reply
    heartbeat = '{"id":1795228071457,"method":"public/heartbeat","code":0}'

    answer = json.loads(reply(heartbeat))

    assert answer == {"id": 1795228071457, "method": "public/respond-heartbeat"}


def test_cryptocom_does_not_answer_book_messages():
    reply = FEEDS["cryptocom"].reply
    update = (
        '{"id":-1,"method":"subscribe","code":0,"result":{"instrument_name":"BTC_USD",'
        '"channel":"book.update","data":[{"update":{"asks":[],"bids":[]}}]}}'
    )
    assert reply(update) is None
    assert reply("not JSON") is None


def test_cryptocom_heartbeat_must_be_noticed_before_the_connection_looks_dead():
    # Its heartbeat comes every 30 s; a silence limit above that would never fire.
    assert FEEDS["cryptocom"].stale_after_s < 30


def test_bitstamp_downloads_its_full_book_and_obeys_reconnect_requests():
    feed = FEEDS["bitstamp"]
    assert feed.rest_snapshot_url.startswith("https://")
    assert feed.rest_snapshot_every_s > 0
    assert feed.reconnect_when('{"event":"bts:request_reconnect","channel":"","data":""}')
    assert not feed.reconnect_when('{"data":{"bids":[]},"event":"data"}')


def test_gemini_asks_for_a_full_book_on_subscribe():
    assert "snapshot=-1" in FEEDS["gemini"].url


def test_feeds_that_send_their_own_book_do_not_download_one():
    for name in ("coinbase", "kraken", "gemini", "cryptocom", "bullish", "lmax"):
        assert FEEDS[name].rest_snapshot_url == ""


# --------------------------------------------------------------------------
# Detecting a missed message (messages in each exchange's real format)
# --------------------------------------------------------------------------


def coinbase_message(sequence, channel="l2_data"):
    return (
        '{"channel":"%s","timestamp":"2026-11-21T08:05:00.601135158Z","sequence_num":%d,'
        '"events":[{"type":"update","product_id":"BTC-USD","updates":[]}]}' % (channel, sequence)
    )


def gemini_update(first, last):
    return (
        '{"e":"depthUpdate","E":1795248360498205395,"s":"btcusd","U":%d,"u":%d,'
        '"b":[["57751.58000","0.4851628800"]],"a":[]}' % (first, last)
    )


def cryptocom_message(u, pu=None):
    chain = '"u":%d' % u if pu is None else '"u":%d,"pu":%d' % (u, pu)
    channel = "book" if pu is None else "book.update"
    return (
        '{"id":-1,"method":"subscribe","code":0,"result":{"instrument_name":"BTC_USD",'
        '"subscription":"book.BTC_USD.50","channel":"%s","depth":50,"data":[{"update":'
        '{"asks":[["57766.73","0.00865","1"]],"bids":[]},"t":1795248385181,'
        '"tt":1795248385174,%s,"cs":675411262}]}}' % (channel, chain)
    )


def gaps(feed_name, messages):
    """What a fresh detector for the feed says about each message, in order."""
    detector = FEEDS[feed_name].gap_detector()
    return [detector(message) for message in messages]


def test_only_feeds_that_send_changes_with_a_cheap_sequence_watch_for_gaps():
    watching = {name for name, feed in FEEDS.items() if feed.gap_detector is not None}
    # Bullish and LMAX send a full book every time, so the next message repairs a gap;
    # Kraken's check needs the whole book; Bitstamp's feed has no sequence at all.
    assert watching == {"coinbase", "gemini", "cryptocom"}


def test_coinbase_numbers_must_rise_by_one_from_zero():
    messages = [coinbase_message(0), coinbase_message(1, "heartbeats"), coinbase_message(2)]
    assert gaps("coinbase", messages) == [None, None, None]
    assert gaps("coinbase", [coinbase_message(0), coinbase_message(2), coinbase_message(3)]) == [
        None,
        "sequence number 1 expected, 2 received",
        None,  # one report for each gap, not one for every message after it
    ]


def test_coinbase_finds_the_number_without_reading_a_four_megabyte_book():
    book = coinbase_message(0)[:-2] + '{"filler":"' + "x" * 4_000_000 + '"}]}'
    assert gaps("coinbase", [book, coinbase_message(1)]) == [None, None]


def test_gemini_updates_must_overlap_and_stale_ones_are_not_gaps():
    messages = [
        gemini_update(100, 100),  # the full book
        gemini_update(100, 105),
        gemini_update(90, 104),  # older than what was applied: stale, not a gap
        gemini_update(105, 110),
        '{"lastUpdateId":110,"symbol":"btcusd","bids":[],"asks":[]}',  # not an update
        gemini_update(113, 120),  # 111 and 112 never came
        gemini_update(120, 121),
    ]
    assert gaps("gemini", messages) == [
        None,
        None,
        None,
        None,
        None,
        "update numbers 111 to 112 missing",
        None,
    ]


def test_cryptocom_each_update_must_name_the_one_before_it():
    heartbeat = '{"id":1795248391819,"method":"public/heartbeat","code":0}'
    messages = [
        '{"id":1,"method":"subscribe","code":0,"channel":"book.BTC_USD.50"}',
        cryptocom_message(500),  # the full book
        cryptocom_message(600, pu=500),
        heartbeat,
        cryptocom_message(700, pu=600),
    ]
    assert gaps("cryptocom", messages) == [None, None, None, None, None]
    broken = [cryptocom_message(500), cryptocom_message(700, pu=600), cryptocom_message(800, 700)]
    assert gaps("cryptocom", broken) == [
        None,
        "update 700 follows 600, but the last one received was 500",
        None,
    ]


@pytest.mark.parametrize("name", ["coinbase", "gemini", "cryptocom"])
def test_a_message_the_detector_does_not_recognise_is_never_a_gap(name):
    odd = ["", "not json", "{}", '{"sequence_num":"x"}', '{"U":1}', '{"pu":5}', "[]" * 500]
    assert gaps(name, odd) == [None] * len(odd)


@pytest.mark.parametrize("name", ["coinbase", "gemini", "cryptocom"])
def test_each_connection_gets_its_own_detector(name):
    first, second = FEEDS[name].gap_detector(), FEEDS[name].gap_detector()
    assert first is not second
