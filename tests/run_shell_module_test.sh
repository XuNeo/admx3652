#!/bin/sh
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/nshlib" "$tmp/sys"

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

# Keep glibc fortify from routing read around the linker wrapper.
"${CC:-cc}" ${CFLAGS:-} -std=c11 -D_GNU_SOURCE -U_FORTIFY_SOURCE \
    -Wall -Wextra -Werror -Wshadow -Wformat=2 \
    -DCONFIG_DAQ1000_DVM_SERVICE_PRIORITY=110 -DCONFIG_DEV_PIPE_SIZE=128 \
    -DCONFIG_INIT_STACKSIZE=1280 -DOPEN_MAX=64 \
    -I"$tmp" -I"$root/src/device" -I"$root/src/wire" \
    "$root/tests/test_shell_module.c" "$root/src/device/shell.c" \
    -Wl,--wrap=ioctl,--wrap=read,--wrap=waitpid ${LDFLAGS:-} -o "$tmp/test_shell_module"
"$tmp/test_shell_module"
