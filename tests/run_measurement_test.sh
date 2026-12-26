#!/bin/sh
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/nuttx/analog"

cat > "$tmp/nuttx/analog/adc.h" <<'STUB'
#pragma once
#include <stdint.h>
struct __attribute__((packed)) adc_msg_s {
    uint8_t am_channel;
    int32_t am_data;
};
STUB
"${CC:-cc}" ${CFLAGS:-} -std=c11 -Wall -Wextra -Werror -Wshadow -Wformat=2 \
    -I"$tmp" -I"$root/src" -I"$root/src/device" -I"$root/src/wire" \
    "$root/tests/test_measurement.c" "$root/src/device/measurement.c" \
    ${LDFLAGS:-} -o "$tmp/test_measurement"
"$tmp/test_measurement"
