#!/bin/sh
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/nuttx/analog" "$tmp/arch/board"

cat > "$tmp/nuttx/analog/adc.h" <<'HEADER'
#pragma once
#include <stdint.h>
struct __attribute__((packed)) adc_msg_s {
    uint8_t am_channel;
    int32_t am_data;
};
HEADER
cat > "$tmp/nuttx/clock.h" <<'HEADER'
#include <time.h>
#define MSEC2TICK(ms) (ms)
#define TICK2MSEC(ticks) (ticks)
clock_t clock_systime_ticks(void);
HEADER
: > "$tmp/nuttx/analog/ad7175.h"
: > "$tmp/nuttx/analog/dac.h"
: > "$tmp/nuttx/config.h"
printf '#define _none(...) ((void)0)\n' > "$tmp/debug.h"
cat > "$tmp/arch/board/board.h" <<'HEADER'
#pragma once
typedef int daq1000_chan_t;
typedef int daq1000_gain_t;
typedef int daq1000_mux_t;
#define DAQ1000_GAIN_x1 0
#define DAQ1000_GAIN_x0P1 1
#define DAQ1000_GAIN_x10 2
#define DAQ1000_MUX_REF_GND 0
#define DAQ1000_MUX_INPUT 1
#define DAQ1000_MUX_REF 2
#define DAQ1000_MUX_DAC 3
#define DAQ1000_MUX_PRECHARGE 4
HEADER

# Call the real dvm_run entry point through startup, scripted I/O and cleanup.
# Real link, acquisition, measurement and config. Wraps audit loans, inject
# readiness (including buffered UART), and skip sleeps.
# Disable glibc fortification here so poll does not bypass --wrap as __poll_chk.
"${CC:-cc}" ${CFLAGS:-} -std=c11 -DCONFIG_NSH_LIBRARY=1 -D_GNU_SOURCE -U_FORTIFY_SOURCE \
    -Wall -Wextra -Werror -Wshadow -Wformat=2 \
    -ffunction-sections -fdata-sections \
    -I"$tmp" -I"$root/src" -I"$root/src/device" -I"$root/src/wire" \
    "$root/tests/test_service_loop.c" "$root/src/device/config.c" \
    "$root/src/device/acquisition.c" "$root/src/device/link.c" \
    "$root/src/device/measurement.c" "$root/src/device/rate.c" \
    -Wl,--gc-sections,--wrap=poll,--wrap=usleep,--wrap=dvm_link_poll \
    -Wl,--wrap=dvm_acquisition_next,--wrap=dvm_acquisition_reset \
    ${LDFLAGS:-} -o "$tmp/test_service_loop"
"$tmp/test_service_loop"
