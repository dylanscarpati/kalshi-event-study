"""Tests for ops/pull.sh, the script that copies the recordings off the server.

The real script is run against a temporary folder standing in for the server. In place of
ssh it is given a tiny stand-in that runs the "remote" command on this machine, so nothing
here opens a network connection. The same test runs on macOS in CI, where bash, tar and the
checksum tool differ from Linux.
"""

from __future__ import annotations

import hashlib
import os
import stat
import subprocess
import time
from pathlib import Path

import pytest

SCRIPT = Path(__file__).resolve().parents[2] / "ops" / "pull.sh"
# The Mac's own bash is at /bin/bash and is an old version (3.2); use it where it exists.
BASH = "/bin/bash" if Path("/bin/bash").exists() else "bash"

STAND_IN_SSH = """#!/bin/bash
# Stands in for ssh in tests: ignores the host and runs the command on this machine.
shift
if [ -n "${BREAK_CHECKSUM_OF:-}" ] && printf '%s' "$*" | grep -q xargs; then
  # Pretend the server reports a different checksum for one file, as a damaged copy would show.
  bash -c "$*" | sed "\\|${BREAK_CHECKSUM_OF}|s/^..../0000/"
else
  exec bash -c "$*"
fi
"""


def add_file(root: Path, path: str, text: str, finished: bool = True) -> Path:
    """Put a file on the pretend server. The recorder makes a file read-only when it closes
    it, so a finished file is read-only here too."""
    file = root / path
    file.parent.mkdir(parents=True, exist_ok=True)
    if file.exists():
        file.chmod(0o644)
    file.write_bytes(text.encode())
    file.chmod(0o444 if finished else 0o644)
    return file


@pytest.fixture
def server(tmp_path):
    """A folder laid out like the server's /data, with finished and unfinished files."""
    root = tmp_path / "server"
    add_file(root, "kraken/2026-11-22/kraken_20261122T010000Z.jsonl.gz", "kraken one")
    add_file(root, "kraken/2026-11-22/kraken_20261122T020000Z.jsonl.gz", "kraken two")
    add_file(root, "kraken/2026-11-23/kraken_20261123T000000Z.jsonl.gz", "being written", False)
    add_file(root, "lmax/2026-11-22/lmax_20261122T010000Z.jsonl.gz", "cut off by a crash", False)
    add_file(root, "lmax/2026-11-22/lmax_20261122T020000Z.jsonl.gz", "lmax two")
    add_file(root, "kalshi/settlements.jsonl", '{"ticker":"A"}\n', False)
    return root


@pytest.fixture
def pull(tmp_path, server):
    stand_in = tmp_path / "stand-in-ssh"
    stand_in.write_text(STAND_IN_SSH)
    stand_in.chmod(0o755)
    destination = tmp_path / "copy"

    def run(*options: str, **extra_env: str) -> subprocess.CompletedProcess:
        env = {
            **os.environ,
            "RECORDER_SSH": str(stand_in),
            "RECORDER_DATA_DIR": str(server),
            "RECORDER_QUIET_S": "0",  # tests must not wait for the quarter hour to pass
            **extra_env,
        }
        return subprocess.run(
            [BASH, str(SCRIPT), *options, "test-host", str(destination)],
            capture_output=True,
            text=True,
            env=env,
            timeout=60,
        )

    run.destination = destination  # type: ignore[attr-defined]
    return run


def copied(destination: Path) -> list[str]:
    return sorted(
        str(p.relative_to(destination))
        for p in destination.rglob("*.jsonl.gz")
        if p.is_file()
    )


def manifest(destination: Path) -> dict[str, str]:
    lines = (destination / "MANIFEST.sha256").read_text().splitlines()
    return {name: digest for digest, name in (line.split("  ", 1) for line in lines)}


FINISHED = [
    "kraken/2026-11-22/kraken_20261122T010000Z.jsonl.gz",
    "kraken/2026-11-22/kraken_20261122T020000Z.jsonl.gz",
    "lmax/2026-11-22/lmax_20261122T010000Z.jsonl.gz",  # not read-only, but a newer file exists
    "lmax/2026-11-22/lmax_20261122T020000Z.jsonl.gz",
]


def test_copies_every_finished_file_and_records_its_checksum(pull, server):
    result = pull()
    assert result.returncode == 0, result.stdout + result.stderr
    assert copied(pull.destination) == FINISHED
    recorded = manifest(pull.destination)
    assert sorted(recorded) == FINISHED
    for name, digest in recorded.items():
        assert digest == hashlib.sha256((server / name).read_bytes()).hexdigest()
        assert (pull.destination / name).read_bytes() == (server / name).read_bytes()


def test_the_file_still_being_written_is_left_for_a_later_run(pull, server):
    pull()
    newest = "kraken/2026-11-23/kraken_20261123T000000Z.jsonl.gz"
    assert newest not in copied(pull.destination)
    # The recorder finishes it and starts the next one.
    (server / newest).chmod(0o444)
    add_file(server, 
        "kraken/2026-11-23/kraken_20261123T010000Z.jsonl.gz", "next", finished=False
    )
    assert pull().returncode == 0
    assert newest in manifest(pull.destination)


def test_a_second_run_copies_nothing(pull):
    pull()
    before = {p: p.stat().st_mtime_ns for p in pull.destination.rglob("*.jsonl.gz")}
    result = pull()
    assert result.returncode == 0
    assert "0 to copy" in result.stdout
    assert {
        p: p.stat().st_mtime_ns for p in pull.destination.rglob("*.jsonl.gz")
    } == before
    assert len(manifest(pull.destination)) == len(FINISHED)


def test_a_dry_run_lists_the_files_and_copies_nothing(pull):
    result = pull("--dry-run")
    assert result.returncode == 0
    assert "4 to copy" in result.stdout
    assert FINISHED[0] in result.stdout
    assert not pull.destination.exists() or copied(pull.destination) == []


def test_a_copy_whose_checksum_differs_is_reported_and_copied_again_next_time(pull):
    bad = FINISHED[1]
    result = pull(BREAK_CHECKSUM_OF=bad)
    assert result.returncode == 1
    assert bad in result.stdout + result.stderr
    assert bad not in manifest(pull.destination)  # never recorded as verified
    assert sorted(manifest(pull.destination)) == [
        name for name in FINISHED if name != bad
    ]
    again = pull()
    assert again.returncode == 0
    assert "1 to copy" in again.stdout
    assert sorted(manifest(pull.destination)) == FINISHED


def test_many_files_are_copied_in_several_batches(pull, server):
    for hour in range(3, 10):  # seven more files, each closed by the recorder
        add_file(server, f"lmax/2026-11-22/lmax_20261122T0{hour}0000Z.jsonl.gz", f"hour {hour}")
    result = pull(RECORDER_BATCH_FILES="3")
    assert result.returncode == 0, result.stdout + result.stderr
    assert len(manifest(pull.destination)) == len(FINISHED) + 7
    assert result.stdout.count("verified 3 of 3") == 3  # eleven files: 3 + 3 + 3 + 2
    assert result.stdout.count("verified 2 of 2") == 1


def test_the_settlement_values_are_copied_on_every_run(pull, server):
    pull()
    copy = pull.destination / "kalshi" / "settlements.jsonl"
    assert copy.read_text() == '{"ticker":"A"}\n'
    add_file(server, 
        "kalshi/settlements.jsonl", '{"ticker":"A"}\n{"ticker":"B"}\n', finished=False
    )
    assert pull().returncode == 0
    assert copy.read_text() == '{"ticker":"A"}\n{"ticker":"B"}\n'


def test_nothing_on_the_server_is_changed(pull, server):
    def state() -> dict:
        return {
            str(p.relative_to(server)): (p.read_bytes(), stat.S_IMODE(p.stat().st_mode))
            for p in server.rglob("*")
            if p.is_file()
        }

    before = state()
    pull()
    assert state() == before


def test_a_server_that_cannot_be_reached_is_an_error(pull, tmp_path):
    result = pull(RECORDER_SSH=str(tmp_path / "no-such-program"))
    assert result.returncode != 0
    assert not (pull.destination / "MANIFEST.sha256").exists() or not manifest(
        pull.destination
    )


def age(file: Path, days: float) -> None:
    """Make a file look as if it was last written this many days ago."""
    then = time.time() - days * 86400
    os.utime(file, (then, then))


def test_prune_deletes_only_verified_recordings_older_than_the_limit(pull, server):
    old = FINISHED[:3]
    for name in old:
        age(server / name, 5)
    result = pull("--prune")
    assert result.returncode == 0, result.stdout + result.stderr
    assert "freed on the server: 3 recording(s)" in result.stdout
    for name in old:
        assert not (server / name).exists()
        assert (pull.destination / name).exists()  # the verified copy stays here
    assert (server / FINISHED[3]).exists()  # verified, but newer than the limit
    assert (server / "kraken/2026-11-23/kraken_20261123T000000Z.jsonl.gz").exists()
    assert (server / "kalshi/settlements.jsonl").exists()
    # A later run copies nothing again and deletes nothing more.
    again = pull("--prune")
    assert again.returncode == 0
    assert "0 to copy" in again.stdout
    assert "freed on the server: 0 recording(s)" in again.stdout


def test_prune_keeps_an_old_file_that_was_never_copied(pull, server):
    unfinished = "kraken/2026-11-23/kraken_20261123T000000Z.jsonl.gz"  # still being written
    age(server / unfinished, 5)
    assert pull("--prune").returncode == 0
    assert (server / unfinished).exists()


def test_prune_keeps_a_file_whose_checksum_no_longer_matches_the_copy(pull, server):
    pull()
    name = FINISHED[0]
    add_file(server, name, "changed after it was copied")
    age(server / name, 5)
    result = pull("--prune")
    assert (server / name).exists()
    assert "checksum differs" in result.stderr


def test_without_prune_old_files_stay_on_the_server(pull, server):
    for name in FINISHED:
        age(server / name, 30)
    assert pull().returncode == 0
    for name in FINISHED:
        assert (server / name).exists()
