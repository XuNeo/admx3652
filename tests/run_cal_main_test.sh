#!/bin/sh
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# NSH, the pure rate module and a local-command stub; no service or hardware.
"${CC:-cc}" ${CFLAGS:-} -std=c11 -D_POSIX_C_SOURCE=200809L \
  -Wall -Wextra -Werror -I"$root/src/device" -I"$root/src/wire" \
  "$root/src/device/cal/main.c" "$root/src/device/rate.c" \
  "$root/tests/test_cal_main.c" \
  -o "$tmp/test_cal_main"
"$tmp/test_cal_main"
