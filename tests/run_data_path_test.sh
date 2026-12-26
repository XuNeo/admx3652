#!/bin/sh
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/nuttx/analog" "$tmp/arch/board"

# Only platform headers are stubbed. Algorithm and endpoint boundaries are
# explicit in each fixture; DATA correction links the real module sources.
cat > "$tmp/nuttx/analog/adc.h" <<'EOF'
#pragma once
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
printf '#define _none(...) ((void)0)\n' > "$tmp/debug.h"
cat > "$tmp/arch/board/board.h" <<'EOF'
#pragma once
typedef int daq1000_chan_t;
typedef int daq1000_gain_t;
typedef int daq1000_mux_t;
#define DAQ1000_GAIN_x1 0
#define DAQ1000_GAIN_x0P1 1
#define DAQ1000_GAIN_x10 2
#define DAQ1000_MUX_INPUT 1
#define DAQ1000_MUX_REF_GND 0
#define DAQ1000_MUX_PRECHARGE 4
#define DAQ1000_MUX_REF 2
#define DAQ1000_MUX_DAC 3
EOF

mkdir -p "$tmp/nshlib" "$tmp/sys"
cat > "$tmp/nshlib/nshlib.h" <<'EOF'
int nsh_consolemain(int argc, char **argv);
EOF
cat > "$tmp/spawn.h" <<'EOF'
#pragma once
#include <stddef.h>
typedef struct { int priority; size_t stacksize; } posix_spawnattr_t;
int task_spawn(const char *, int (*)(int, char **), const void *,
               const posix_spawnattr_t *, char *const [], char *const []);
EOF
cat > "$tmp/sys/ioctl.h" <<'EOF'
#pragma GCC system_header
#include_next <sys/ioctl.h>
#define FIONSPACE 0x7d00
EOF
if [ "${1:-}" = shell ]; then
    "${CC:-cc}" ${CFLAGS:-} -std=c11 -DCONFIG_NSH_LIBRARY=1 -D_GNU_SOURCE \
      -Wall -Wextra -Werror -Wshadow -Wformat=2 \
      -DCONFIG_DAQ1000_DVM_SERVICE_PRIORITY=110 -DCONFIG_DEV_PIPE_SIZE=128 \
      -DCONFIG_INIT_STACKSIZE=1280 -DOPEN_MAX=64 \
      -ffunction-sections -fdata-sections -I"$tmp" -I"$root/src" -I"$root/src/device" -I"$root/src/wire" \
      "$root/tests/test_shell.c" "$root/src/device/shell.c" \
      "$root/src/device/config.c" "$root/src/device/link.c" "$root/src/device/transport.c" \
      "$root/src/wire/dvm_wire.c" \
      -Wl,--gc-sections,--wrap=ioctl ${LDFLAGS:-} -o "$tmp/test_shell"
    "$tmp/test_shell"
    exit
fi

# Algorithm wrappers record calls and forward to the real implementations.
# Calibration command wrappers abort: this target exercises correction, not
# calibration mutations. gc-sections drops the unused service-loop entry.
"${CC:-cc}" ${CFLAGS:-} -std=c11 -DCONFIG_NSH_LIBRARY=1 -D_GNU_SOURCE \
  -Wall -Wextra -Werror -Wshadow -Wformat=2 \
  -DCONFIG_DAQ1000_DVM_SERVICE_PRIORITY=110 -DCONFIG_DEV_PIPE_SIZE=128 \
  -DCONFIG_INIT_STACKSIZE=1280 -DOPEN_MAX=64 \
  -ffunction-sections -fdata-sections \
  -I"$tmp" -I"$root/src" -I"$root/src/device" -I"$root/src/wire" \
  "$root/tests/test_data_path.c" "$root/src/device/config.c" \
  "$root/src/device/acquisition.c" "$root/src/device/link.c" "$root/src/device/shell.c" "$root/src/device/cal/self.c" \
  "$root/src/device/cal/voltage.c" "$root/src/device/measurement.c" "$root/src/device/cal/calibration.c" \
  -Wl,--gc-sections,--wrap=dvm_self_apply,--wrap=dvm_voltage_apply \
  -Wl,--wrap=dvm_cal_take_local,--wrap=dvm_cal_submit,--wrap=dvm_cal_step,--wrap=dvm_cal_finish \
  ${LDFLAGS:-} -o "$tmp/test_data_path"
"$tmp/test_data_path"
