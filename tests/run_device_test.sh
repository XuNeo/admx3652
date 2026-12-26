#!/bin/sh
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/nuttx/analog" "$tmp/arch/board"

# Minimal NuttX ABI stubs. The test supplies the clock and ADC read.
cat > "$tmp/nuttx/analog/adc.h" <<'EOF'
#include <stdint.h>
struct __attribute__((packed)) adc_msg_s {
  uint8_t am_channel;
  int32_t am_data;
};
EOF
cat > "$tmp/nuttx/clock.h" <<'EOF'
#include <time.h>
#define MSEC2TICK(ms) (ms)
#define TICK2MSEC(ticks) (ticks)
clock_t clock_systime_ticks(void);
EOF
: > "$tmp/nuttx/analog/ad7175.h"
: > "$tmp/nuttx/analog/dac.h"
: > "$tmp/nuttx/config.h"
cat > "$tmp/debug.h" <<'EOF'
#define _none(...) ((void)0)
void test_cal_log(const char *format, ...);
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

run_test()
{
  test=$1
  shift
  acquisition="$root/src/device/acquisition.c"
  if [ "$test" = config ]; then acquisition=; fi
  "${CC:-cc}" ${CFLAGS:-} -std=c11 -D_DEFAULT_SOURCE -DLITTLEFS_SUPER_MAGIC=0x0a732923 -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
    -I"$tmp" -I"$root/src" -I"$root/src/device" -I"$root/src/wire" \
    $acquisition "$root/tests/test_$test.c" "$@" -Wl,--gc-sections -o "$tmp/test_$test"
  "$tmp/test_$test"
}

case ${1:-acquisition} in
  acquisition) run_test acquisition ;;
  config) run_test config "$root/src/device/config.c" ;;
  handler) run_test cal_handler -DCONFIG_DAQ1000_DVM_LOG_INFO=1 \
    -DCONFIG_DAQ1000_DVM_LOG_WARN=1 -DCONFIG_DAQ1000_DVM_LOG_ERROR=1 \
    "$root/src/device/cal/handler.c" "$root/src/device/cal/tables.c" "$root/src/device/cal/external.c" "$root/src/device/cal/self.c" "$root/src/wire/dvm_wire.c" ;;
  *) exit 2 ;;
esac
