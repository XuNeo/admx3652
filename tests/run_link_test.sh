#!/bin/sh
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/nshlib" "$tmp/sys" "$tmp/nuttx/analog"
: > "$tmp/nuttx/config.h"

cat > "$tmp/nuttx/analog/adc.h" <<'HEADER'
#pragma once
#include <stdint.h>
struct __attribute__((packed)) adc_msg_s {
    uint8_t am_channel;
    int32_t am_data;
};
HEADER
if [ "${1:-}" = no_nsh ]; then
    printf '#define _none(...) ((void)0)\n' > "$tmp/debug.h"
    "${CC:-cc}" ${CFLAGS:-} -std=c11 -D_GNU_SOURCE \
        -Wall -Wextra -Werror -Wshadow -Wformat=2 -ffunction-sections -fdata-sections \
        -I"$tmp" -I"$root/src" -I"$root/src/device" -I"$root/src/wire" \
        "$root/tests/test_no_nsh.c" "$root/src/device/link.c" \
        "$root/src/device/transport.c" "$root/src/device/cal/calibration.c" "$root/src/wire/dvm_wire.c" \
        -Wl,--gc-sections ${LDFLAGS:-} -o "$tmp/test_no_nsh"
    "$tmp/test_no_nsh"
    exit
fi

cat > "$tmp/nshlib/nshlib.h" <<'HEADER'
int nsh_consolemain(int argc, char **argv);
HEADER
cat > "$tmp/spawn.h" <<'HEADER'
#pragma once
#include <stddef.h>
typedef struct { int priority; size_t stacksize; } posix_spawnattr_t;
int task_spawn(const char *, int (*)(int, char **), const void *,
               const posix_spawnattr_t *, char *const [], char *const []);
HEADER
cat > "$tmp/sys/ioctl.h" <<'HEADER'
#pragma GCC system_header
#include_next <sys/ioctl.h>
#define FIONSPACE 0x7d00
HEADER

# Keep glibc fortify from routing open/read around the linker wrappers.
"${CC:-cc}" ${CFLAGS:-} -std=c11 -DCONFIG_NSH_LIBRARY=1 -D_GNU_SOURCE -U_FORTIFY_SOURCE \
    -Wall -Wextra -Werror -Wshadow -Wformat=2 \
    -DCONFIG_DAQ1000_DVM_SERVICE_PRIORITY=110 -DCONFIG_DEV_PIPE_SIZE=128 \
    -DCONFIG_INIT_STACKSIZE=1280 -DOPEN_MAX=64 \
    -I"$tmp" -I"$root/src/device" -I"$root/src/wire" \
    "$root/tests/test_link.c" "$root/src/device/link.c" \
    "$root/src/device/transport.c" "$root/src/device/shell.c" "$root/src/wire/dvm_wire.c" \
    -Wl,--wrap=open,--wrap=close,--wrap=ioctl,--wrap=read,--wrap=write,--wrap=waitpid \
    ${LDFLAGS:-} -o "$tmp/test_link"
"$tmp/test_link"
