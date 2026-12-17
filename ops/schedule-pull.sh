#!/bin/bash
# Makes your Mac run ops/pull.sh --prune every hour on its own, so the recordings are copied
# here and the server's disk never fills. Run it once on the Mac, from the repository:
#
#     bash ops/schedule-pull.sh                       server "recorder", copies to ~/btc-data
#     bash ops/schedule-pull.sh root@HOST ~/folder    name the server and the folder yourself
#     bash ops/schedule-pull.sh --remove              stop the hourly runs
#
# Before scheduling, it runs one copy in the foreground, so a login problem shows up now and
# not silently at 3 AM. The ssh login must work without a password prompt (a key in
# ~/.ssh/config); the scheduled runs use BatchMode, so they fail instead of waiting for one.
#
# A sleeping Mac does not copy; macOS runs the missed hour when it wakes. With RECORDER_KEEP_DAYS
# at its default of 2, the server only fills if the Mac misses copies for longer than the disk
# lasts beyond that. Each run's output goes to pull.log in the copy folder.
#
# The script is copied to ~/Library/Application Support/btc-pull, because macOS stops scheduled
# jobs from reading ~/Documents and ~/Desktop. Run this again after changing ops/pull.sh.
set -euo pipefail

label=com.btc-recorder.pull
plist="$HOME/Library/LaunchAgents/$label.plist"
home="$HOME/Library/Application Support/btc-pull"

if [ "${1:-}" = "--remove" ]; then
  launchctl bootout "gui/$(id -u)/$label" 2>/dev/null || true
  rm -f "$plist"
  echo "hourly copies stopped; the copy folder is untouched"
  exit 0
fi

[ "$(uname)" = Darwin ] || { echo "this schedules a job on macOS; run it on the Mac" >&2; exit 1; }

host="${1:-recorder}"
dest="${2:-$HOME/btc-data}"
mkdir -p "$dest" "$home" "$HOME/Library/LaunchAgents"
dest="$(cd "$dest" && pwd)"
install -m 755 "$(dirname "$0")/pull.sh" "$home/pull.sh"

export RECORDER_SSH="ssh -o BatchMode=yes -o ServerAliveInterval=60 -o ConnectTimeout=30"
echo "first copy, in the foreground (the first one can take a while):"
bash "$home/pull.sh" --prune "$host" "$dest"

cat > "$plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key><string>$label</string>
  <key>ProgramArguments</key>
  <array>
    <string>/bin/bash</string>
    <string>$home/pull.sh</string>
    <string>--prune</string>
    <string>$host</string>
    <string>$dest</string>
  </array>
  <key>EnvironmentVariables</key>
  <dict>
    <key>RECORDER_SSH</key><string>$RECORDER_SSH</string>
    <key>RECORDER_KEEP_DAYS</key><string>${RECORDER_KEEP_DAYS:-2}</string>
    <key>PATH</key><string>/usr/bin:/bin:/usr/sbin:/sbin:/opt/homebrew/bin:/usr/local/bin</string>
  </dict>
  <key>StartInterval</key><integer>3600</integer>
  <key>LowPriorityIO</key><true/>
  <key>StandardOutPath</key><string>$dest/pull.log</string>
  <key>StandardErrorPath</key><string>$dest/pull.log</string>
</dict>
</plist>
EOF

launchctl bootout "gui/$(id -u)/$label" 2>/dev/null || true
launchctl bootstrap "gui/$(id -u)" "$plist"
echo "scheduled: every hour, log in $dest/pull.log"
echo "stop with: bash ops/schedule-pull.sh --remove"
