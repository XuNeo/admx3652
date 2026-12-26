#!/bin/sh
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/nuttx/analog" "$tmp/arch/board"

# Minimal NuttX ABI. The test supplies ADC, time and persistence boundaries.
cat > "$tmp/nuttx/analog/adc.h" <<'EOF'
#include <stdint.h>
struct __attribute__((packed)) adc_msg_s {
  uint8_t am_channel;
  int32_t am_data;
};
EOF
cat > "$tmp/nuttx/clock.h" <<'EOF'
#pragma once
#include <stdint.h>
#include <time.h>
/* Match the NuttX 32-bit unsigned clock_t, including tick wrap. */
#define clock_t uint32_t
#define MSEC2TICK(ms) (((ms) + 5) / 10)
#define TICK2MSEC(ticks) ((ticks) * 10)
clock_t clock_systime_ticks(void);
EOF
: > "$tmp/nuttx/analog/ad7175.h"
: > "$tmp/nuttx/analog/dac.h"
: > "$tmp/nuttx/config.h"
cat > "$tmp/debug.h" <<'EOF'
#define _none(...) ((void)0)
void test_cal_log(const char *format, ...)
    __attribute__((format(printf, 1, 2)));
#define _info test_cal_log
#define _warn test_cal_log
#define _err test_cal_log
EOF
cat > "$tmp/arch/board/board.h" <<'EOF'
typedef int daq1000_chan_t;
#define DAQ1000_GAIN_x1 0
#define DAQ1000_GAIN_x0P1 1
#define DAQ1000_GAIN_x10 2
typedef int daq1000_gain_t;
typedef int daq1000_mux_t;
#define DAQ1000_MUX_INPUT 1
#define DAQ1000_MUX_REF_GND 0
#define DAQ1000_MUX_PRECHARGE 4
#define DAQ1000_MUX_REF 2
#define DAQ1000_MUX_DAC 3

EOF

"${CC:-cc}" ${CFLAGS:-} -std=c11 -DCONFIG_NSH_LIBRARY=1 -D_DEFAULT_SOURCE \
    -DLITTLEFS_SUPER_MAGIC=0x0a732923 -DCONFIG_DAQ1000_DVM_LOG_WARN=1 \
    -Wall -Wextra -Werror -Wshadow -Wformat=2 \
    -ffunction-sections -fdata-sections -include "$tmp/nuttx/clock.h" \
    -I"$tmp" -I"$root/src" -I"$root/src/device" -I"$root/src/wire" \
    "$root/tests/test_calibration.c" "$root/src/device/config.c" \
    "$root/src/device/acquisition.c" "$root/src/device/rate.c" "$root/src/wire/dvm_wire.c" \
    "$root/src/device/cal/calibration.c" "$root/src/device/cal/handler.c" "$root/src/device/cal/tables.c" \
    "$root/src/device/cal/external.c" "$root/src/device/cal/store.c" \
    "$root/src/device/cal/self.c" "$root/src/device/cal/voltage.c" \
    -Wl,--gc-sections,--wrap=dvm_reconfigure,--wrap=dvm_cal_store_load,--wrap=dvm_cal_store_save \
    ${LDFLAGS:-} -o "$tmp/test_calibration"
"$tmp/test_calibration"
