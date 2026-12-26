#!/usr/bin/env bash
# Run from the prepared build directory. A fresh directory holds all results.
set -eu
cd "$(dirname "$0")"
if [[ ! ${1:-} =~ ^[a-zA-Z0-9_-]+$ || ! ${2:-} =~ ^[1-9][0-9]*$ || ! ${3:-} =~ ^[1-9][0-9]*$ ]]; then
  echo "Usage: ./launch.sh NAME DURATION_SECONDS CHECKPOINT_SECONDS" >&2
  exit 2
fi
name="aloe-soak-$1"
test ! -e "$1"
systemd-run --user --collect --unit="$name" --working-directory="$PWD" \
  --property=MemoryHigh=8G --property=MemoryMax=10G --property=MemorySwapMax=0 \
  --property=RuntimeMaxSec="$(($2 + 300))s" --property=TimeoutStopSec=20s \
  --property=LimitCORE=0 --property=Nice=5 --property=UMask=0077 \
  --property=TasksMax=192 \
  --property="StandardOutput=append:$PWD/$1.service.log" --property=StandardError=inherit \
  --setenv=SOAK_UNIT="$name.service" \
  /usr/bin/systemd-inhibit --what=sleep --mode=block --why="Aloe local soak $1" \
  /usr/bin/python3 -u "$PWD/run.py" "$1" "$2" "$3"
