#!/usr/bin/env bash
# Copies the recordings from the recording server to this computer and checks every copy.
# Run it on your own computer (not on the server), as often as you like:
#
#     bash ops/pull.sh --dry-run            only list what would be copied
#     bash ops/pull.sh                      copy from the ssh host "recorder" to ~/btc-data
#     bash ops/pull.sh root@HOST ~/folder   name the server and the folder yourself
#
# What it does:
#   1. Asks the server which recording files are finished. A file is finished when the
#      recorder has closed it (it is then read-only), or when a newer file of the same
#      exchange exists (the recorder never goes back to an older file).
#   2. Copies the finished files this computer does not have yet, a batch at a time.
#   3. Computes each file's SHA-256 checksum on the server and again on the copy. Only a
#      copy whose checksum matches is written into MANIFEST.sha256 in the folder. A file
#      that does not match is reported and copied again on the next run.
#   4. Copies Kalshi's settlement values (kalshi/settlements.jsonl), which change all the time.
#
# It never changes or deletes anything on the server. To protect the recording, the server's
# side runs at low priority, and no batch starts in the two minutes before a quarter hour.
#
# The server's address belongs in ~/.ssh/config on this computer, never in this repository.
set -euo pipefail

dry_run=0
if [ "${1:-}" = "--dry-run" ]; then
  dry_run=1
  shift
fi
host="${1:-recorder}"
dest="${2:-$HOME/btc-data}"

data_dir="${RECORDER_DATA_DIR:-/data}"             # where the recordings are on the server
batch_files="${RECORDER_BATCH_FILES:-25}"          # files copied and checked at a time
quiet_s="${RECORDER_QUIET_S:-120}"                 # no batch starts this close to a quarter hour
ssh_command="${RECORDER_SSH:-ssh -o ServerAliveInterval=60}"  # the tests replace this

# Runs a command on the server. Whatever is piped into this function reaches that command.
remote() {
  # shellcheck disable=SC2086  # ssh_command is deliberately split into the program and options
  $ssh_command "$host" "$1"
}

# Prints "checksum  name" for each file named; macOS calls the tool shasum, Linux sha256sum.
if command -v sha256sum >/dev/null 2>&1; then
  checksums() { sha256sum "$@"; }
else
  checksums() { shasum -a 256 "$@"; }
fi
# The same choice, as text to run on the server.
remote_checksums='if command -v sha256sum >/dev/null 2>&1; then c=sha256sum; else c="shasum -a 256"; fi'

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
export LC_ALL=C  # one sorting order everywhere, so the lists below can be compared

# 1. Which files are finished?
remote "cd '$data_dir' && find . -name '*.jsonl.gz' -type f | sed 's|^\./||'" \
  < /dev/null | sort > "$work/all"
remote "cd '$data_dir' && find . -name '*.jsonl.gz' -type f -perm 444 | sed 's|^\./||'" \
  < /dev/null | sort > "$work/read-only"
# The newest file of each exchange: names sort by time, so it is the last one in each folder
# named after an exchange (the part before the first "/").
awk -F/ '{ newest[$1] = $0 } END { for (feed in newest) print newest[feed] }' "$work/all" |
  sort > "$work/newest"
comm -23 "$work/all" "$work/newest" | sort -u - "$work/read-only" > "$work/finished"

# 2. Which of them are not here yet?
manifest="$dest/MANIFEST.sha256"
if [ -f "$manifest" ]; then
  sed 's/^[0-9a-f]*  //' "$manifest" | sort > "$work/have"
else
  : > "$work/have"
fi
comm -23 "$work/finished" "$work/have" > "$work/new"

count() { wc -l < "$1" | tr -d ' '; }
echo "$(count "$work/finished") finished file(s) on the server, $(count "$work/have") already here," \
  "$(count "$work/new") to copy"
if [ "$dry_run" = 1 ]; then
  head -n 20 "$work/new"
  [ "$(count "$work/new")" -le 20 ] || echo "... and more"
  exit 0
fi

mkdir -p "$dest"
touch "$manifest"

# Copies the files named in $1 from the server into $dest, keeping their folders. A copy
# already here under one of these names was never verified (or it would not be on the
# list), so it is removed first.
copy_files() {
  (cd "$dest" && xargs rm -f < "$1")
  remote "cd '$data_dir' && nice -n 15 tar cf - -T -" < "$1" | tar xf - -C "$dest"
}
# Writes "checksum  name" lines for the files named in $1: on the server, then for the copies.
server_checksums() {
  remote "cd '$data_dir' && $remote_checksums && nice -n 15 xargs \$c" < "$1" | sort
}
copy_checksums() {
  # A file that did not arrive gets no line here, and so counts as not verified.
  (cd "$dest" && while read -r name; do checksums "$name" 2>/dev/null || true; done < "$1") | sort
}

# Waits if a quarter hour is less than quiet_s seconds away: those are the seconds the
# project measures, and a large copy should not compete with the recorders then.
wait_for_a_quiet_moment() {
  local into_quarter=$(( $(date -u +%s) % 900 ))
  if [ $(( 900 - into_quarter )) -le "$quiet_s" ]; then
    echo "pausing $(( 900 - into_quarter + 5 )) s for the quarter hour"
    sleep $(( 900 - into_quarter + 5 ))
  fi
}

# 3. Copy and check, a batch at a time.
failed=0
if [ -s "$work/new" ]; then
  split -l "$batch_files" "$work/new" "$work/batch."
  for batch in "$work"/batch.*; do
    wait_for_a_quiet_moment
    server_checksums "$batch" > "$work/server-sums"
    copy_files "$batch"
    copy_checksums "$batch" > "$work/copy-sums"
    # Lines in both lists are files whose copy has the server's checksum.
    comm -12 "$work/server-sums" "$work/copy-sums" > "$work/good"
    cat "$work/good" >> "$manifest"
    bad=$(( $(count "$batch") - $(count "$work/good") ))
    echo "verified $(count "$work/good") of $(count "$batch") file(s) in this batch"
    if [ "$bad" -gt 0 ]; then
      failed=$(( failed + bad ))
      echo "checksum differs (will be copied again next time):" >&2
      sed 's/^[0-9a-f]*  //' "$work/good" | sort | comm -23 "$batch" - >&2
    fi
  done
fi

# 4. Kalshi's settlement values: one small file that keeps growing, copied whole each time.
if remote "test -f '$data_dir/kalshi/settlements.jsonl'" < /dev/null; then
  echo "kalshi/settlements.jsonl" > "$work/values"
  server_checksums "$work/values" > "$work/server-sums"
  copy_files "$work/values"
  copy_checksums "$work/values" > "$work/copy-sums"
  if cmp -s "$work/server-sums" "$work/copy-sums"; then
    echo "settlement values copied: $(count "$dest/kalshi/settlements.jsonl") market(s)"
  else
    # It may have been rewritten between the checksum and the copy; the next run settles it.
    echo "settlement values changed while being copied; run again" >&2
  fi
fi

echo "$(count "$manifest") file(s) verified in $dest"
if [ "$failed" -gt 0 ]; then
  echo "$failed file(s) failed their check; run this again" >&2
  exit 1
fi
