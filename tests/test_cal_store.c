/* Run from src/ on Linux:
 * cc -std=c11 -Wall -Wextra -Werror -Idevice -Iwire \
 *   -DLITTLEFS_SUPER_MAGIC=0x0a732923 \
 *   ../tests/test_cal_store.c device/cal/store.c device/cal/store_io.c wire/dvm_wire.c \
 *   -Wl,--wrap=statfs,--wrap=open,--wrap=fsync,--wrap=unlink,--wrap=rename \
 *   -o /tmp/test_cal_store && /tmp/test_cal_store
 */

#define _GNU_SOURCE

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "cal/store.h"
#include "dvm_wire.h"

#define SLOT0 "/data/dvm-ext0.0"
#define SLOT1 "/data/dvm-ext0.1"
#define TEMP "/data/dvm-ext0.tmp"
#define OTHER_SLOT "/data/dvm-ext1.0"
#define OTHER_NEXT "/data/dvm-ext1.1"
#define LEGACY_SLOT "/data/dvm-cal.0"
#define CODES_OFFSET 11
#define REFS_OFFSET 59
#define POINTS_OFFSET 71
#define FCS_OFFSET (POINTS_OFFSET + DVM_CAL_MAX_POINTS * 8)
#define RECORD_SIZE (FCS_OFFSET + 2)

static unsigned long g_fstype;
static int g_fs_error;
static const char* g_open_error_path;
static int g_open_error;
static bool g_fsync_error;
static bool g_close_error;
static bool g_unlink_error;
static bool g_rename_error;
static bool g_stage_corrupt;
static bool g_short_io;
static int g_io_fd = -1;
static bool g_interrupt_read;
static bool g_interrupt_write;
static bool g_interrupt_eof;
static int g_read_error;
static bool g_zero_write;

int __real_open(const char* path, int flags, ...);
int __real_fsync(int fd);
int __real_unlink(const char* path);
int __real_rename(const char* oldpath, const char* newpath);

static const char* host_path(const char* path)
{
    assert(strncmp(path, "/data/", 6) == 0);
    return path + 6;
}

int __wrap_statfs(const char* path, struct statfs* fs)
{
    assert(strcmp(path, "/data") == 0);
    if (g_fs_error != 0) {
        errno = g_fs_error;
        return -1;
    }

    fs->f_type = g_fstype;
    return 0;
}

int __wrap_open(const char* path, int flags, ...)
{
    int mode = 0;

    if (g_open_error_path != NULL && strcmp(path, g_open_error_path) == 0) {
        errno = g_open_error;
        return -1;
    }

    if (flags & O_CREAT) {
        va_list ap;

        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
    }

    int fd = __real_open(host_path(path), flags, mode);
    if (g_short_io) {
        g_io_fd = fd;
    }

    return fd;
}

/* Interpose only the selected store fd without changing the linker wraps. */
ssize_t read(int fd, void* buf, size_t count)
{
    if (g_short_io && fd == g_io_fd) {
        if (g_read_error) {
            errno = g_read_error;
            return -1;
        }

        if (g_interrupt_read || (count == 1 && g_interrupt_eof)) {
            if (count == 1) {
                g_interrupt_eof = false;
            }

            g_interrupt_read = false;
            errno = EINTR;
            return -1;
        }

        if (count > 5) {
            count = 5;
        }
    }

    return syscall(SYS_read, fd, buf, count);
}

#ifdef __GLIBC__
/* glibc's fortified read has a separate entry point at -O1 and above. */
ssize_t __read_chk(int fd, void* buf, size_t count, size_t buf_size)
{
    assert(count <= buf_size);
    return read(fd, buf, count);
}
#endif

ssize_t write(int fd, const void* buf, size_t count)
{
    if (g_short_io && fd == g_io_fd) {
        if (g_interrupt_write) {
            g_interrupt_write = false;
            errno = EINTR;
            return -1;
        }

        if (g_zero_write) {
            return 0;
        }

        if (count > 5) {
            count = 5;
        }
    }

    return syscall(SYS_write, fd, buf, count);
}

int __wrap_fsync(int fd)
{
    if (g_fsync_error) {
        errno = EIO;
        return -1;
    }

    if (g_stage_corrupt) {
        uint8_t byte = 0;

        assert(pwrite(fd, &byte, 1, 0) == 1);
    }

    if (g_close_error) {
        /* Force cal_stage's close to fail after a successful fsync without
         * adding a linker wrapper outside this task's file scope.
         */

        assert(__real_fsync(fd) == 0);
        assert(close(fd) == 0);
        return 0;
    }

    return __real_fsync(fd);
}

int __wrap_unlink(const char* path)
{
    if (g_unlink_error) {
        errno = EACCES;
        return -1;
    }

    return __real_unlink(host_path(path));
}

int __wrap_rename(const char* oldpath, const char* newpath)
{
    /* NuttX unlinks an existing destination before rename. The store must
     * never exercise that path, and a failed commit must leave the last slot.
     */

    assert(access(host_path(newpath), F_OK) == -1 && errno == ENOENT);
    if (g_rename_error) {
        errno = EIO;
        return -1;
    }

    return __real_rename(host_path(oldpath), host_path(newpath));
}

static void check_load(const struct dvm_cal_store* want)
{
    struct dvm_cal_store got;

    /* Model a restart: no previous in-memory state is available. */

    memset(&got, 0xa5, sizeof(got));
    assert(dvm_cal_store_load(&got, 0) == 0);
    assert(got.valid_gains == want->valid_gains);
    assert(got.zero_ready == want->zero_ready);
    assert(memcmp(got.points, want->points, sizeof(got.points)) == 0);
    assert(memcmp(got.pending_zero_code, want->pending_zero_code,
               sizeof(got.pending_zero_code))
        == 0);
    assert(memcmp(got.zero_code, want->zero_code,
               sizeof(got.zero_code))
        == 0);
    assert(memcmp(got.reference_code, want->reference_code,
               sizeof(got.reference_code))
        == 0);
    assert(memcmp(got.az_code, want->az_code, sizeof(got.az_code)) == 0);
    assert(memcmp(got.reference_uv, want->reference_uv,
               sizeof(got.reference_uv))
        == 0);
}

static void check_error(int error)
{
    struct dvm_cal_store store;
    uint8_t before[sizeof(store)];
    struct dvm_cal_store empty = { 0 };

    memset(&store, 0xa5, sizeof(store));
    memcpy(before, &store, sizeof(store));
    assert(dvm_cal_store_load(&store, 0) == error);
    assert(memcmp(&store, before, sizeof(store)) == 0);
    assert(dvm_cal_store_save(&empty, 0) == error);
}

static void read_record(const char* path, uint8_t* bytes, size_t size)
{
    uint8_t extra;
    int fd = open(path, O_RDONLY);

    assert(fd >= 0);
    assert(read(fd, bytes, size) == (ssize_t)size);
    assert(read(fd, &extra, 1) == 0);
    assert(close(fd) == 0);
}

static void write_record(const char* path, const uint8_t* bytes, size_t size)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);

    assert(fd >= 0);
    assert(write(fd, bytes, size) == (ssize_t)size);
    assert(close(fd) == 0);
}

static void clear_records(void)
{
    const char* paths[] = { SLOT0, SLOT1, TEMP };

    for (unsigned int i = 0; i < 3; i++) {
        assert(unlink(paths[i]) == 0 || errno == ENOENT);
    }
}

static void set_zero(struct dvm_cal_store* store)
{
    store->zero_ready = true;
    for (unsigned int g = 0; g < 3; g++) {
        store->pending_zero_code[g] = 0x800000 + g;
    }
}

static void set_gain(struct dvm_cal_store* store, unsigned int g)
{
    const uint32_t references[3] = { 1999984, 9990012, 199998 };

    store->zero_code[g] = store->pending_zero_code[g];
    store->reference_code[g] = 0xd55555 + g;
    store->az_code[g] = 0x8000ff - g;
    store->reference_uv[g] = references[g];
    store->valid_gains |= 1u << g;
}

static void check_mount(void)
{
    struct dvm_cal_store empty = { 0 };

    g_fs_error = ENOENT;
    check_error(-ENOENT);
    g_fs_error = EIO;
    check_error(-EIO);
    g_fs_error = 0;
    check_error(-ENODEV);
    assert(access(host_path(TEMP), F_OK) == -1 && errno == ENOENT);

    g_fstype = LITTLEFS_SUPER_MAGIC;
    check_load(&empty);
    g_open_error_path = SLOT0;
    g_open_error = EACCES;
    check_error(-EACCES);
    g_open_error_path = SLOT1;
    g_open_error = EIO;
    check_error(-EIO);
    g_open_error_path = NULL;

    /* A leftover incomplete stage is not a published record. */

    write_record(TEMP, (const uint8_t*)"bad", 3);
    check_load(&empty);
}

static void check_rounds(void)
{
    struct dvm_cal_store store = { 0 };
    uint8_t bytes[RECORD_SIZE];
    set_zero(&store);
    assert(dvm_cal_store_save(&store, 0) == 0);
    check_load(&store);
    for (unsigned int gain = 0; gain < 3; gain++) {
        struct dvm_cal_store old = store;
        set_gain(&store, gain);
        g_fsync_error = true;
        assert(dvm_cal_store_save(&store, 0) == -EIO);
        g_fsync_error = false;
        check_load(&old);
        assert(dvm_cal_store_save(&store, 0) == 0);
        check_load(&store);
    }
    read_record(SLOT1, bytes, sizeof(bytes));
    assert(memcmp(bytes, "DVC\6", 4) == 0 && dvm_get_le32(bytes + 4) == 3);
    assert(bytes[8] == 0 && bytes[9] == 7 && bytes[10] == 1);
    assert(dvm_get_le16(bytes + FCS_OFFSET) == dvm_wire_fcs16(bytes, FCS_OFFSET));
    store.pending_zero_code[2]++;
    assert(dvm_cal_store_save(&store, 0) == 0);
    check_load(&store);
    clear_records();
}

/* Both slot orders must survive sequence wrap and a missing older slot. */
static void check_sequence_wrap(void)
{
    struct dvm_cal_store old = { 0 };
    uint8_t bytes[RECORD_SIZE];
    set_zero(&old);
    assert(dvm_cal_store_save(&old, 0) == 0);
    read_record(SLOT0, bytes, sizeof(bytes));
    dvm_put_le32(bytes + 4, UINT32_MAX);
    dvm_put_le16(bytes + FCS_OFFSET, dvm_wire_fcs16(bytes, FCS_OFFSET));
    write_record(SLOT0, bytes, sizeof(bytes));

    struct dvm_cal_store next = old;
    set_gain(&next, 0);
    assert(dvm_cal_store_save(&next, 0) == 0);
    check_load(&next);
    read_record(SLOT1, bytes, sizeof(bytes));
    assert(dvm_get_le32(bytes + 4) == 0);
    assert(unlink(SLOT0) == 0);
    check_load(&next);
    assert(dvm_cal_store_save(&old, 0) == 0);
    check_load(&old);
    read_record(SLOT0, bytes, sizeof(bytes));
    assert(dvm_get_le32(bytes + 4) == 1);
    clear_records();
}

static void check_invalid_state(void)
{
    struct dvm_cal_store good = { 0 };
    set_zero(&good);
    set_gain(&good, 2);
    assert(dvm_cal_store_save(&good, 0) == 0);
    for (unsigned int i = 0; i < 10; i++) {
        struct dvm_cal_store bad = good;
        switch (i) {
        case 0:
            bad.valid_gains = 8;
            break;
        case 1:
            bad.zero_ready = false;
            break;
        case 2:
            bad.reference_uv[0] = 200000;
            break;
        case 3:
            bad.reference_uv[2] = 2000000;
            break;
        case 4:
            bad.pending_zero_code[0] = 0;
            break;
        case 5:
            bad.zero_code[0] = 0x800000;
            break;
        case 6:
            bad.az_code[2] = 0x1000000;
            break;
        case 7:
            bad.reference_code[2] = bad.zero_code[2];
            break;
        case 8:
            bad.az_code[2] = 0xffffff;
            break;
        case 9:
            bad.reference_code[2] = 0;
            break;
        }
        assert(dvm_cal_store_save(&bad, 0) == -EINVAL);
        check_load(&good);
    }
    clear_records();
}

static void check_commit_errors(void)
{
    struct dvm_cal_store old = { 0 };
    struct dvm_cal_store store;

    set_zero(&old);
    set_gain(&old, 0);
    assert(dvm_cal_store_save(&old, 0) == 0);
    store = old;
    set_gain(&store, 1);
    assert(dvm_cal_store_save(&store, 0) == 0);
    old = store;
    set_gain(&store, 2);

    g_open_error_path = TEMP;
    g_open_error = ENOSPC;
    assert(dvm_cal_store_save(&store, 0) == -ENOSPC);
    g_open_error_path = NULL;
    check_load(&old);
    g_stage_corrupt = true;
    assert(dvm_cal_store_save(&store, 0) == -EIO);
    g_stage_corrupt = false;
    check_load(&old);
    g_close_error = true;
    assert(dvm_cal_store_save(&store, 0) == -EBADF);
    g_close_error = false;
    check_load(&old);
    g_unlink_error = true;
    assert(dvm_cal_store_save(&store, 0) == -EACCES);
    g_unlink_error = false;
    check_load(&old);
    g_rename_error = true;
    assert(dvm_cal_store_save(&store, 0) == -EIO);
    g_rename_error = false;
    check_load(&old);
    assert(access(host_path(SLOT0), F_OK) == -1 && errno == ENOENT);
    assert(dvm_cal_store_save(&store, 0) == 0);
    check_load(&store);
    clear_records();
}

static void check_short_io(void)
{
    struct dvm_cal_store old = { 0 };

    set_zero(&old);
    set_gain(&old, 0);
    assert(dvm_cal_store_save(&old, 0) == 0);
    struct dvm_cal_store next = old;
    set_gain(&next, 1);

    g_short_io = true;
    check_load(&old);
    g_interrupt_read = g_interrupt_write = g_interrupt_eof = true;
    assert(dvm_cal_store_save(&next, 0) == 0);
    assert(!g_interrupt_read && !g_interrupt_write && !g_interrupt_eof);
    check_load(&next);

    g_zero_write = true;
    assert(dvm_cal_store_save(&old, 0) == -EIO);
    g_zero_write = false;
    check_load(&next);

    g_read_error = ENOENT; /* read(), not open(), cannot report an absent slot. */
    check_error(-EIO);
    g_read_error = 0;
    check_load(&next);
    g_short_io = false;
    g_io_fd = -1;
    clear_records();
}

static void init_full(struct dvm_cal_store* store)
{
    memset(store, 0, sizeof(*store));
    for (unsigned int ch = 0; ch < 2; ch++) {
        set_zero(store);
        for (unsigned int g = 0; g < 3; g++) {
            set_gain(store, g);
        }
    }
}

static void check_point_error(struct dvm_cal_store* store,
    uint8_t gain, uint32_t code, uint32_t uv,
    int error)
{
    struct dvm_cal_store old = *store;
    int ret = dvm_cal_store_point(store, gain, code, uv);

    if (ret != error) {
        fprintf(stderr, "point gain%u code%u uv%u: %d, expected %d\n",
            gain, code, uv, ret, error);
    }

    assert(ret == error);
    assert(memcmp(store, &old, sizeof(old)) == 0);
}

static void check_points(void)
{
    struct dvm_cal_store store;
    struct dvm_cal_store base;
    struct dvm_cal_store old;
    const uint32_t thresholds[] = { 20000, 100000, 2000 };

    assert(sizeof(struct dvm_cal_point) == 8);
    assert(sizeof(store.points) == 64);
    assert(sizeof(store) == 128);
    init_full(&base);
    store = base;
    assert(dvm_cal_store_point(NULL, 0, 0x900000, 500000) == -EINVAL);
    assert(dvm_cal_store_load(NULL, 0) == -EINVAL);
    assert(dvm_cal_store_save(NULL, 0) == -EINVAL);
    check_point_error(&store, 3, 0x900000, 500000, -EINVAL);
    check_point_error(&store, 255, 0x900000, 500000, -EINVAL);
    store.valid_gains = 0;
    check_point_error(&store, 0, 0x900000, 500000, -EINVAL);
    store = base;
    store.reference_code[0] = store.zero_code[0];
    check_point_error(&store, 0, 0x900000, 500000, -EINVAL);
    store = base;
    store.az_code[0] = 0xffffff;
    check_point_error(&store, 0, 0x900000, 500000, -EINVAL);
    store = base;
    store.reference_uv[0] = UINT32_MAX;
    check_point_error(&store, 0, 0x900000, 500000, -EINVAL);
    store = base;
    check_point_error(&store, 0, store.zero_code[0], 1, -ERANGE);
    check_point_error(&store, 0, store.reference_code[0],
        1000000, -ERANGE);
    check_point_error(&store, 0, UINT32_MAX, 500000, -ERANGE);
    check_point_error(&store, 0, 0x1000000, 500000, -ERANGE);
    check_point_error(&store, 0, 0, 500000, -ERANGE);
    check_point_error(&store, 0, 0x900000, 0, -ERANGE);
    check_point_error(&store, 0, 0x900000,
        store.reference_uv[0], -ERANGE);
    check_point_error(&store, 0, 0x900000, UINT32_MAX, -ERANGE);
    assert(dvm_cal_store_point(&store, 0, store.zero_code[0] + 1,
               1)
        == 0);
    assert(dvm_cal_store_point(&store, 0, store.reference_code[0] - 1,
               store.reference_uv[0] - 1)
        == 1);
    assert(dvm_cal_store_save(&store, 0) == 0);
    check_load(&store);
    clear_records();

    /* Unsorted pool slots preserve insertion IDs and exact input voltages. */

    store = base;
    assert(dvm_cal_store_point(&store, 0, 0xa00000, 1000005) == 0);
    assert(dvm_cal_store_point(&store, 1, 0xa00000, 1000005) == 1);
    assert(dvm_cal_store_point(&store, 0, 0x900000, 500003) == 2);
    assert(store.points[1].gain == 1);
    assert(memcmp(&store, &base, offsetof(struct dvm_cal_store, points)) == 0);
    assert(dvm_cal_store_point(&store, 0, 0xa00008, 1000006) == 0);
    assert(dvm_get_le32(store.points[0].uv) == 1000006);
    assert(dvm_cal_store_point(&store, 0, 0xa00100, 1040007) == 3);
    check_point_error(&store, 0, 0xa00000, 1040007, -EINVAL);
    check_point_error(&store, 0, 0xa00100, 1000006, -EINVAL);
    check_point_error(&store, 0, 0x980000, 400000, -EINVAL);
    check_point_error(&store, 0, 0xb00000, 500003, -EINVAL);
    old = store;
    assert(dvm_cal_store_delete(&store, 0, 1) == -EINVAL);
    assert(dvm_cal_store_delete(&store, 1, 2) == -EINVAL);
    assert(dvm_cal_store_delete(&store, 0, 7) == -ENOENT);
    assert(dvm_cal_store_delete(&store, 0, 8) == -EINVAL);
    assert(dvm_cal_store_delete(&store, 3, 0) == -EINVAL);
    assert(dvm_cal_store_delete(NULL, 0, 0) == -EINVAL);
    assert(memcmp(&store, &old, sizeof(old)) == 0);
    assert(dvm_cal_store_delete(&store, 0, 0) == 0);
    assert(memcmp(&store.points[1], &old.points[1],
               sizeof(store.points) - sizeof(store.points[0]))
        == 0);
    assert(dvm_cal_store_delete(&store, 0, 0) == -ENOENT);
    assert(dvm_cal_store_point(&store, 0, 0x980000, 750001) == 0);
    assert(dvm_cal_store_save(&store, 0) == 0);
    check_load(&store);
    clear_records();

    /* A full bank rejects a ninth point but still replaces a near point. */
    store = base;
    for (unsigned int i = 0; i < DVM_CAL_MAX_POINTS; i++) {
        uint8_t gain = i % 3;
        uint32_t uv = thresholds[gain] * (1 + 3 * (i / 3)) + 5;
        assert(dvm_cal_store_point(&store, gain,
                   0x900000 + (i / 3) * 0x10000, uv)
            == (int)i);
    }
    check_point_error(&store, 0, 0x950000, 300005, -ENOSPC);
    old = store;
    assert(dvm_cal_store_point(&store, 0, 0x900123, 20006) == 0);
    dvm_put_le24(old.points[0].code, 0x900123);
    dvm_put_le32(old.points[0].uv, 20006);
    assert(memcmp(&store, &old, sizeof(old)) == 0);
    assert(dvm_cal_store_delete(&store, 1, 7) == 0);
    assert(dvm_cal_store_point(&store, 0, 0x950000, 300005) == 7);
    assert(dvm_cal_store_save(&store, 0) == 0);
    check_load(&store);
    clear_records();
}

static void check_point_drift(void)
{
    struct dvm_cal_store store;
    struct dvm_cal_store old;

    init_full(&store);
    dvm_put_le24(store.points[7].code, 11967128);
    dvm_put_le32(store.points[7].uv, 1000005);
    store.points[7].gain = 0;
    old = store;
    assert(dvm_cal_store_point(&store, 0, 11967121, 1000006) == 7);
    dvm_put_le24(old.points[7].code, 11967121);
    dvm_put_le32(old.points[7].uv, 1000006);
    assert(memcmp(&store, &old, sizeof(old)) == 0);

    /* Same uV replaces regardless of slow code drift, never rounds uV. */

    dvm_put_le24(store.points[7].code, 11967128);
    dvm_put_le32(store.points[7].uv, 1000005);
    old = store;
    assert(dvm_cal_store_point(&store, 0, 11967120, 1000005) == 7);
    dvm_put_le24(old.points[7].code, 11967120);
    assert(memcmp(&store, &old, sizeof(old)) == 0);
    assert(dvm_cal_store_save(&store, 0) == 0);
    check_load(&store);
    clear_records();

    /* Code closeness does not merge distant voltages, or bypass strict
     * code/uV ordering against another point.
     */

    assert(dvm_cal_store_point(&store, 0, 11967121, 1040006) == 0);
    check_point_error(&store, 0, 11967121, 1080007, -EINVAL);
    check_point_error(&store, 0, 11967122, 1000006, -EINVAL);
}

static void check_point_resolution(void)
{
    const uint32_t thresholds[] = { 20000, 100000, 2000 };
    struct dvm_cal_store store;
    struct dvm_cal_store base;
    struct dvm_cal_store old;

    init_full(&base);
    for (unsigned int gain = 0; gain < 3; gain++) {
        uint32_t threshold = thresholds[gain];
        uint32_t uv = threshold * 5 + 7;
        uint32_t code = base.zero_code[gain] + 10000;
        int slot = gain;

        /* Use identical uV/code on all gains to exercise isolation. */

        store = base;
        for (unsigned int g = 0; g < 3; g++) {
            assert(dvm_cal_store_point(&store, g, 0x900000,
                       150007)
                == (int)g);
        }

        old = store;
        assert(dvm_cal_store_point(&store, gain, 0x900001,
                   150008)
            == slot);
        dvm_put_le24(old.points[slot].code, 0x900001);
        dvm_put_le32(old.points[slot].uv, 150008);
        assert(memcmp(&store, &old, sizeof(old)) == 0);

        /* The nominal 1% boundary is inclusive in both directions,
         * independent of each channel's actual reference and code span.
         */

        for (unsigned int narrow = 0; narrow < 2; narrow++) {
            store = base;
            if (narrow) {
                store.reference_code[gain] = code + 500;
            }

            assert(dvm_cal_store_point(&store, gain, code, uv) == 0);
            old = store;
            assert(dvm_cal_store_point(&store, gain, code + 1,
                       uv + threshold)
                == 0);
            dvm_put_le24(old.points[0].code, code + 1);
            dvm_put_le32(old.points[0].uv, uv + threshold);
            assert(memcmp(&store, &old, sizeof(old)) == 0);
            assert(dvm_cal_store_point(&store, gain, code,
                       uv)
                == 0);
            assert(dvm_get_le32(store.points[0].uv) == uv);
        }

        store = base;
        assert(dvm_cal_store_point(&store, gain, code, uv) == 0);
        assert(dvm_cal_store_point(&store, gain, code + 1,
                   uv + threshold + 1)
            == 1);
        assert(dvm_get_le32(store.points[0].uv) == uv);
        assert(dvm_get_le32(store.points[1].uv) == uv + threshold + 1);
        store = base;
        assert(dvm_cal_store_point(&store, gain, code, uv) == 0);
        assert(dvm_cal_store_point(&store, gain, code - 1,
                   uv - threshold - 1)
            == 1);
        assert(dvm_get_le32(store.points[0].uv) == uv);
        assert(dvm_get_le32(store.points[1].uv) == uv - threshold - 1);
        assert(dvm_cal_store_save(&store, 0) == 0);
        check_load(&store);
        clear_records();
    }
}

static void check_point_candidates(void)
{
    struct dvm_cal_store store;
    struct dvm_cal_store base;
    struct dvm_cal_store old;
    uint32_t code;

    init_full(&base);
    code = base.zero_code[0] + 10000;
    assert(dvm_cal_store_point(&base, 0, code, 1000005) == 0);
    assert(dvm_cal_store_point(&base, 0, code + 100, 1030005) == 1);
    base.points[7] = base.points[0];
    base.points[2] = base.points[1];
    memset(&base.points[0], 0, sizeof(base.points[0]));
    memset(&base.points[1], 0, sizeof(base.points[1]));

    /* Nearest uV wins, even if another code is almost exact. Slot2 is
     * closer in uV but farther in code; changing only slot2 proves priority.
     */

    store = base;
    old = store;
    assert(dvm_cal_store_point(&store, 0, code + 1, 1019006) == 2);
    dvm_put_le24(old.points[2].code, code + 1);
    dvm_put_le32(old.points[2].uv, 1019006);
    assert(memcmp(&store, &old, sizeof(old)) == 0);

    /* Equal uV distance always chooses low slot, not nearest ADC code. */

    store = base;
    old = store;
    assert(dvm_cal_store_point(&store, 0, code + 1, 1015005) == 2);
    dvm_put_le24(old.points[2].code, code + 1);
    dvm_put_le32(old.points[2].uv, 1015005);
    assert(memcmp(&store, &old, sizeof(old)) == 0);
    store = base;
    store.points[2] = base.points[7];
    store.points[7] = base.points[2];
    old = store;
    assert(dvm_cal_store_point(&store, 0, code + 99, 1015005) == 2);
    dvm_put_le24(old.points[2].code, code + 99);
    dvm_put_le32(old.points[2].uv, 1015005);
    assert(memcmp(&store, &old, sizeof(old)) == 0);

    /* Validate the nearest candidate against ALL other points. Do not
     * fall back to a farther slot merely because that would pass order.
     */

    store = base;
    check_point_error(&store, 0, code, 1029005, -EINVAL);
    check_point_error(&store, 0, code - 1, 1029005, -EINVAL);
    assert(dvm_cal_store_point(&store, 0, code + 1000, 1100007) == 0);
    check_point_error(&store, 0, code + 1000, 1120008, -EINVAL);
    assert(dvm_cal_store_save(&store, 0) == 0);
    check_load(&store);
    clear_records();
}

static void check_clear(void)
{
    struct dvm_cal_store store;
    init_full(&store);
    for (uint8_t gain = 0; gain < 3; gain++) {
        assert(dvm_cal_store_point(&store, gain, 0x900000, 10000) == gain);
    }
    struct dvm_cal_store old = store;
    dvm_cal_store_clear(NULL, 0, false);
    dvm_cal_store_clear(&store, 3, false);
    assert(memcmp(&store, &old, sizeof(old)) == 0);
    dvm_cal_store_clear(&store, 1, true);
    memset(&old.points[1], 0, sizeof(old.points[1]));
    assert(memcmp(&store, &old, sizeof(old)) == 0);
    assert(dvm_cal_store_save(&store, 0) == 0);
    check_load(&store);

    dvm_cal_store_clear(&store, 1, false);
    assert(store.valid_gains == 5 && !store.zero_ready);
    assert(store.reference_uv[1] == 0 && store.reference_code[1] == 0);
    assert(store.reference_uv[0] == old.reference_uv[0]);
    assert(store.reference_uv[2] == old.reference_uv[2]);
    assert(dvm_cal_store_save(&store, 0) == 0);
    check_load(&store);
    dvm_cal_store_clear(&store, UINT8_MAX, false);
    assert(dvm_cal_store_save(&store, 0) == 0);
    memset(&old, 0, sizeof(old));
    check_load(&old);
    clear_records();
}

static void check_point_records(void)
{
    struct dvm_cal_store good;
    struct dvm_cal_store bad;
    struct dvm_cal_store old;
    uint8_t original[RECORD_SIZE];
    uint8_t bytes[RECORD_SIZE];
    uint8_t check[RECORD_SIZE];
    const struct dvm_cal_point empty = { 0 };

    init_full(&good);
    assert(dvm_cal_store_point(&good, 0, 0x900000, 500000) == 0);
    assert(dvm_cal_store_point(&good, 0, 0xa00000, 1000000) == 1);
    assert(dvm_cal_store_save(&good, 0) == 0);
    read_record(SLOT0, original, sizeof(original));
    for (unsigned int i = 0; i < 8; i++) {
        bad = good;
        switch (i) {
        case 0:
            bad.points[0].gain = 6;
            break;
        case 1:
            bad.points[0].gain = 255;
            break;
        case 2:
            bad.valid_gains &= ~1u;
            break;
        case 3:
            dvm_put_le24(bad.points[0].code, 0xffffff);
            break;
        case 4:
            dvm_put_le32(bad.points[0].uv, UINT32_MAX);
            break;
        case 5:
            dvm_put_le32(bad.points[0].uv, 1500000);
            break;
        case 6:
            dvm_put_le32(bad.points[0].uv, 1000000);
            break;
        case 7:
            dvm_put_le24(bad.points[0].code, 0xa00000);
            break;
        }

        assert(dvm_cal_store_save(&bad, 0) == -EINVAL);
        check_load(&good);
    }

    /* CRC covers all pool bytes, even an empty slot. Semantic corruption
     * with a recomputed CRC is also rejected without touching either file.
     */

    for (unsigned int i = 0; i < 5; i++) {
        memcpy(bytes, original, sizeof(bytes));
        switch (i) {
        case 0:
            bytes[POINTS_OFFSET + 3] ^= 1;
            break;
        case 1:
            bytes[POINTS_OFFSET + (DVM_CAL_MAX_POINTS - 1) * 8] ^= 1;
            break;
        case 2:
            bytes[POINTS_OFFSET + 7] = 255;
            break;
        case 3:
            dvm_put_le32(bytes + POINTS_OFFSET + 3, 1500000);
            break;
        case 4:
            dvm_put_le24(bytes + POINTS_OFFSET, 0xa00000);
            break;
        }

        if (i >= 2) {
            dvm_put_le16(bytes + FCS_OFFSET,
                dvm_wire_fcs16(bytes, FCS_OFFSET));
        }

        write_record(SLOT0, bytes, sizeof(bytes));
        check_error(-EBADMSG);
        read_record(SLOT0, check, sizeof(check));
        assert(memcmp(check, bytes, sizeof(check)) == 0);
    }

    write_record(SLOT0, original, sizeof(original));
    old = good;
    assert(dvm_cal_store_point(&good, 0, 0x900001, 500001) == 0);
    g_fsync_error = true;
    assert(dvm_cal_store_save(&good, 0) == -EIO);
    g_fsync_error = false;
    check_load(&old);
    g_close_error = true;
    assert(dvm_cal_store_save(&good, 0) == -EBADF);
    g_close_error = false;
    check_load(&old);
    g_rename_error = true;
    assert(dvm_cal_store_save(&good, 0) == -EIO);
    g_rename_error = false;
    check_load(&old);
    assert(dvm_cal_store_save(&good, 0) == 0);
    check_load(&good);
    old = good;
    assert(dvm_cal_store_delete(&good, 0, 1) == 0);
    assert(memcmp(&good.points[1], &empty, sizeof(empty)) == 0);
    g_rename_error = true;
    assert(dvm_cal_store_save(&good, 0) == -EIO);
    g_rename_error = false;
    check_load(&old);
    assert(dvm_cal_store_save(&good, 0) == 0);
    check_load(&good);
    clear_records();
}

static void check_bad_record(void)
{
    struct dvm_cal_store store = { 0 };
    uint8_t original[RECORD_SIZE];
    uint8_t bytes[RECORD_SIZE + 1];
    uint8_t check[RECORD_SIZE + 1];

    set_zero(&store);
    set_gain(&store, 2);
    assert(dvm_cal_store_save(&store, 0) == 0);
    assert(dvm_cal_store_save(&store, 0) == 0);
    read_record(SLOT0, original, sizeof(original));

    /* A good latest slot must not conceal a damaged older slot. */

    for (unsigned int i = 0; i < 11; i++) {
        size_t size = RECORD_SIZE;

        memcpy(bytes, original, sizeof(original));
        switch (i) {
        case 0:
            bytes[REFS_OFFSET + 8] ^= 1;
            break;
        case 1:
            bytes[CODES_OFFSET + (9 + 2) * 4 + 3] = 1;
            break;
        case 2:
            bytes[3] = 1;
            break;
        case 3:
            size = 1;
            break;
        case 4:
            bytes[RECORD_SIZE] = 0;
            size++;
            break;
        case 5:
            bytes[9] = 8;
            break;
        case 6:
            bytes[10] = 0;
            break;
        case 7:
            dvm_put_le32(bytes + REFS_OFFSET, 2000000);
            break;
        case 8:
            bytes[10] |= 4;
            break;
        case 9:
            dvm_put_le32(bytes + 4, 1);
            break;
        case 10:
            dvm_put_le32(bytes + 4, 4);
            break;
        }

        if (i != 0) {
            dvm_put_le16(bytes + FCS_OFFSET,
                dvm_wire_fcs16(bytes, FCS_OFFSET));
        }

        write_record(SLOT0, bytes, size);
        check_error(-EBADMSG);
        read_record(SLOT0, check, size);
        assert(memcmp(check, bytes, size) == 0);
    }

    write_record(SLOT0, original, sizeof(original));
    read_record(SLOT1, original, sizeof(original));
    original[0] = 'X';
    write_record(SLOT1, original, sizeof(original));
    check_error(-EBADMSG);
    clear_records();

    clear_records();
}

static void check_channel_files(void)
{
    struct dvm_cal_store channels[2];
    struct dvm_cal_store got;
    uint8_t saved[RECORD_SIZE];
    uint8_t check[RECORD_SIZE];
    uint8_t legacy[325] = { 'D', 'V', 'C', 4 };
    struct dvm_cal_store empty = { 0 };

    write_record(LEGACY_SLOT, legacy, sizeof(legacy));
    check_load(&empty);
    assert(dvm_cal_store_load(&got, 1) == 0 && memcmp(&got, &empty, sizeof(got)) == 0);
    for (uint8_t ch = 0; ch < 2; ch++) {
        init_full(&channels[ch]);
        channels[ch].reference_uv[0] += ch;
        for (unsigned int i = 0; i < DVM_CAL_MAX_POINTS; i++) {
            assert(dvm_cal_store_point(&channels[ch], 0, 0x900000 + i * 10000,
                       50000 + i * 50000)
                == (int)i);
        }
        assert(dvm_cal_store_point(&channels[ch], 0, 0xa00000, 600000) == -ENOSPC);
        assert(dvm_cal_store_save(&channels[ch], ch) == 0);
    }
    read_record(SLOT0, saved, sizeof(saved));
    assert(!memcmp(saved, "DVC\6", 4) && dvm_get_le32(saved + 4) == 0 && saved[8] == 0);
    read_record(OTHER_SLOT, check, sizeof(check));
    assert(dvm_get_le32(check + 4) == 0 && check[8] == 1);

    /* Clear CH1 and publish: neither CH0 nor the old format is touched. */
    dvm_cal_store_clear(&channels[1], UINT8_MAX, false);
    assert(dvm_cal_store_save(&channels[1], 1) == 0);
    assert(dvm_cal_store_load(&got, 1) == 0 && got.valid_gains == 0 && !got.zero_ready);
    read_record(SLOT0, check, sizeof(check));
    assert(memcmp(saved, check, sizeof(check)) == 0);
    uint8_t old[sizeof(legacy)];
    read_record(LEGACY_SLOT, old, sizeof(old));
    assert(memcmp(legacy, old, sizeof(old)) == 0);

    /* CH0's record in CH1's slot is invalid even with a valid FCS. */
    write_record(OTHER_SLOT, saved, sizeof(saved));
    assert(dvm_cal_store_load(&got, 1) == -EBADMSG);
    assert(dvm_cal_store_save(&empty, 1) == -EBADMSG);
    check_load(&channels[0]);
    assert(dvm_cal_store_delete(&channels[0], 0, 7) == 0);
    assert(dvm_cal_store_save(&channels[0], 0) == 0);
    check_load(&channels[0]);
    assert(dvm_cal_store_load(&got, 2) == -EINVAL);
    assert(dvm_cal_store_save(&empty, 2) == -EINVAL);
    clear_records();
    assert(unlink(OTHER_SLOT) == 0 && unlink(OTHER_NEXT) == 0 && unlink(LEGACY_SLOT) == 0);
}

int main(void)
{
    char dir[] = "/tmp/dvm-cal-store.XXXXXX";

    assert(mkdtemp(dir) != NULL && chdir(dir) == 0);
    check_mount();
    check_rounds();
    check_sequence_wrap();
    check_invalid_state();
    check_commit_errors();
    check_short_io();
    check_channel_files();
    check_point_drift();
    check_point_resolution();
    check_point_candidates();
    check_points();
    check_clear();
    check_point_records();
    check_bad_record();
    assert(chdir("/") == 0 && rmdir(dir) == 0);
    puts("cal_store: pass");
    return 0;
}
