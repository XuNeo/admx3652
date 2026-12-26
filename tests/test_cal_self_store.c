#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

#include "cal/self_store.h"
#include "rate.h"

#define BANK_SIZE 894u
#define LEGACY_SIZE 102u
#define TABLE_OFFSET 12u
#define ENTRY_SIZE 88u
#define RATE_COUNT 10u

enum operation { OPEN,
    READ,
    WRITE,
    SYNC,
    CLOSE,
    UNLINK,
    RENAME,
    NOPS };
static unsigned g_calls[NOPS];
static int g_fault_op = -1;
static unsigned g_fault_at;
static int g_fault_errno = EIO;
static int g_fd = -1;
static unsigned g_max_open;
static bool g_partial;
static bool g_read_interrupt;
static bool g_write_interrupt;
static bool g_eof_interrupt;
static bool g_zero_write;
static bool g_stage_corrupt;
static long g_fstype = LITTLEFS_SUPER_MAGIC;
static int g_fs_error;
static unsigned g_fault_cases;
static uint32_t rates[RATE_COUNT];
static const char* const paths[] = {
    "dvm-selfbank0.0",
    "dvm-selfbank0.1",
    "dvm-selfbank0.tmp",
    "dvm-selfbank1.0",
    "dvm-selfbank1.1",
    "dvm-selfbank1.tmp",
    "dvm-self0.0",
    "dvm-self0.1",
    "dvm-self1.0",
    "dvm-self1.1",
};

int __real_open(const char* path, int flags, ...);
ssize_t __real_read(int fd, void* buf, size_t count);
ssize_t __real_write(int fd, const void* buf, size_t count);
int __real_fsync(int fd);
int __real_close(int fd);
int __real_unlink(const char* path);
int __real_rename(const char* oldpath, const char* newpath);

static bool fault(enum operation op)
{
    g_calls[op]++;
    if ((int)op == g_fault_op && g_calls[op] == g_fault_at) {
        errno = g_fault_errno;
        return true;
    }

    return false;
}

static const char* host_path(const char* path)
{
    assert(strncmp(path, "/data/", 6) == 0);
    return path + 6;
}

int __wrap_statfs(const char* path, struct statfs* fs)
{
    assert(strcmp(path, "/data") == 0);
    if (g_fs_error) {
        errno = g_fs_error;
        return -1;
    }

    fs->f_type = g_fstype;
    return 0;
}

int __wrap_open(const char* path, int flags, ...)
{
    assert(g_fd == -1); /* Hard regression: NEVER two simultaneous lfs fds. */
    if (fault(OPEN)) {
        return -1;
    }

    int mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
    }

    int fd = __real_open(host_path(path), flags, mode);
    if (fd >= 0) {
        g_fd = fd;
        g_max_open = 1;
    }

    return fd;
}

ssize_t __wrap_read(int fd, void* buf, size_t count)
{
    assert(fd == g_fd && count <= 102);
    if (fault(READ)) {
        return -1;
    }

    if (g_read_interrupt || (g_eof_interrupt && count == 1)) {
        g_read_interrupt = false;
        if (count == 1) {
            g_eof_interrupt = false;
        }

        errno = EINTR;
        return -1;
    }

    return __real_read(fd, buf, g_partial && count > 7 ? 7 : count);
}

#ifdef __GLIBC__
/* Keep read fault injection active when glibc fortifies the read call. */
ssize_t __read_chk(int fd, void* buf, size_t count, size_t buf_size)
{
    assert(count <= buf_size);
    return __wrap_read(fd, buf, count);
}
#endif

ssize_t __wrap_write(int fd, const void* buf, size_t count)
{
    assert(fd == g_fd && count <= 102);
    if (fault(WRITE)) {
        return -1;
    }

    if (g_zero_write) {
        g_zero_write = false;
        return 0;
    }

    if (g_write_interrupt) {
        g_write_interrupt = false;
        errno = EINTR;
        return -1;
    }

    return __real_write(fd, buf, g_partial && count > 7 ? 7 : count);
}

int __wrap_fsync(int fd)
{
    assert(fd == g_fd);
    if (fault(SYNC)) {
        return -1;
    }

    if (g_stage_corrupt) {
        uint8_t byte = 0;
        assert(pwrite(fd, &byte, 1, 0) == 1);
    }

    return __real_fsync(fd);
}

int __wrap_close(int fd)
{
    assert(fd == g_fd);
    bool broken = fault(CLOSE);
    int error = errno;
    int ret = __real_close(fd);
    g_fd = -1;
    errno = error;
    return broken ? -1 : ret;
}

int __wrap_unlink(const char* path)
{
    return fault(UNLINK) ? -1 : __real_unlink(host_path(path));
}

int __wrap_rename(const char* oldpath, const char* newpath)
{
    return fault(RENAME) ? -1 : __real_rename(host_path(oldpath), host_path(newpath));
}

static void reset_fault(void)
{
    assert(g_fd == -1);
    memset(g_calls, 0, sizeof(g_calls));
    g_fault_op = -1;
    g_fault_errno = EIO;
    g_partial = g_read_interrupt = g_write_interrupt = false;
    g_eof_interrupt = g_zero_write = g_stage_corrupt = false;
    g_fstype = LITTLEFS_SUPER_MAGIC;
    g_fs_error = 0;
}

static void reset_files(void)
{
    reset_fault();
    for (unsigned int i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        assert(__real_unlink(paths[i]) == 0 || errno == ENOENT);
    }
}

static struct dvm_self_table table(unsigned int rate, unsigned int tag)
{
    struct dvm_self_table value = { .rate_mhz = rates[rate],
        .fingerprint = 0x01020304 + tag };
    for (unsigned int i = 0; i < DVM_SELF_POINTS; i++) {
        value.point[i].high = (1000 + 1000 * i + tag) * 256;
        value.point[i].low = (2000 + 2000 * i + tag) * 256;
    }

    return value;
}

static void check_load(const struct dvm_self_table* expected, unsigned int ch,
    uint32_t rate)
{
    struct dvm_self_table got;
    memset(&got, 0xa5, sizeof(got));
    assert(dvm_self_store_load(&got, ch, rate) == 0);
    assert(memcmp(&got, expected, sizeof(got)) == 0);
    assert(g_fd == -1);
}

static void check_empty(unsigned int ch, uint32_t rate)
{
    struct dvm_self_table empty = { 0 };
    check_load(&empty, ch, rate);
}

static void check_error(int error, unsigned int ch)
{
    struct dvm_self_table got;
    memset(&got, 0xa5, sizeof(got));
    struct dvm_self_table before = got;
    assert(dvm_self_store_load(&got, ch, rates[0]) == error);
    assert(memcmp(&got, &before, sizeof(got)) == 0);
    struct dvm_self_table value = table(0, 0);
    assert(dvm_self_store_save(&value, ch) == error);
    assert(dvm_self_store_clear(ch, rates[0]) == error);
    assert(dvm_self_store_clear(ch, 0) == error);
}

static void read_record(const char* path, uint8_t* record, size_t size)
{
    int fd = __real_open(path, O_RDONLY);
    assert(fd >= 0);
    assert(__real_read(fd, record, size) == (ssize_t)size);
    uint8_t extra;
    assert(__real_read(fd, &extra, 1) == 0);
    assert(__real_close(fd) == 0);
}

static void write_record(const char* path, uint8_t* record, size_t size)
{
    dvm_put_le16(record + size - 2, dvm_wire_fcs16(record, size - 2));
    int fd = __real_open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(fd >= 0);
    assert(__real_write(fd, record, size) == (ssize_t)size);
    assert(__real_close(fd) == 0);
}

static void legacy(unsigned int ch, unsigned int slot, unsigned int rate,
    unsigned int tag, uint32_t sequence)
{
    struct dvm_self_table value = table(rate, tag);
    uint8_t record[LEGACY_SIZE] = { 0 };
    char path[32];
    snprintf(path, sizeof(path), "dvm-self%u.%u", ch, slot);
    memcpy(record, "DVS\1", 4);
    record[4] = ch;
    dvm_put_le16(record + 6, LEGACY_SIZE);
    dvm_put_le32(record + 8, sequence);
    dvm_put_le32(record + 12, value.rate_mhz);
    dvm_put_le32(record + 16, value.fingerprint);
    for (unsigned int i = 0; i < DVM_SELF_POINTS; i++) {
        dvm_put_le32(record + 20 + i * 8, value.point[i].high);
        dvm_put_le32(record + 24 + i * 8, value.point[i].low);
    }

    write_record(path, record, sizeof(record));
}

static void test_rates_and_clear(void)
{
    reset_files();
    struct dvm_self_table wanted[2][RATE_COUNT];
    for (unsigned int round = 0; round < 3; round++) {
        for (unsigned int ch = 0; ch < 2; ch++) {
            for (unsigned int r = 0; r < RATE_COUNT; r++) {
                wanted[ch][r] = table(r, round * 100 + ch * 10 + r);
                assert(dvm_self_store_save(&wanted[ch][r], ch) == 0);
            }
        }

        for (unsigned int ch = 0; ch < 2; ch++) {
            for (unsigned int r = 0; r < RATE_COUNT; r++) {
                check_load(&wanted[ch][r], ch, rates[r]);
            }
        }
    }

    uint8_t record[BANK_SIZE];
    read_record(paths[0], record, sizeof(record));
    assert(memcmp(record, "DVS\2", 4) == 0);
    assert(record[4] == 0 && record[5] == 0);
    assert(dvm_get_le16(record + 6) == BANK_SIZE);
    assert(dvm_get_le32(record + 8) == 28);
    assert(dvm_get_le16(record + BANK_SIZE - 2) == dvm_wire_fcs16(record, BANK_SIZE - 2));
    for (unsigned int r = 0; r < RATE_COUNT; r++) {
        assert(dvm_get_le32(record + TABLE_OFFSET + r * ENTRY_SIZE) == rates[r]);
    }

    const uint32_t unknown[] = { 0, 5000, 49960, 50000, 59919, 59921, 12500001 };
    for (unsigned int i = 0; i < sizeof(unknown) / sizeof(unknown[0]); i++) {
        check_empty(0, unknown[i]);
        struct dvm_self_table bad = wanted[0][0];
        bad.rate_mhz = unknown[i];
        assert(dvm_self_store_save(&bad, 0) == -EINVAL);
        if (unknown[i])
            assert(dvm_self_store_clear(0, unknown[i]) == -EINVAL);
    }

    assert(dvm_self_store_clear(0, rates[4]) == 0);
    check_empty(0, rates[4]);
    for (unsigned int r = 0; r < RATE_COUNT; r++) {
        if (r != 4)
            check_load(&wanted[0][r], 0, rates[r]);
        check_load(&wanted[1][r], 1, rates[r]);
    }

    assert(dvm_self_store_clear(0, 0) == 0);
    for (unsigned int r = 0; r < RATE_COUNT; r++) {
        check_empty(0, rates[r]);
        check_load(&wanted[1][r], 1, rates[r]);
    }

    assert(dvm_self_store_save(&wanted[0][4], 0) == 0);
    check_load(&wanted[0][4], 0, rates[4]);
    assert(dvm_self_store_load(NULL, 0, rates[0]) == -EINVAL);
    assert(dvm_self_store_save(NULL, 0) == -EINVAL);
    assert(dvm_self_store_load(&wanted[0][0], 2, rates[0]) == -EINVAL);
    assert(dvm_self_store_save(&wanted[0][0], 2) == -EINVAL);
    assert(dvm_self_store_clear(2, 0) == -EINVAL);
    struct dvm_self_table empty = { 0 };
    assert(dvm_self_store_save(&empty, 0) == -EINVAL);
    struct dvm_self_table invalid = table(0, 0);
    invalid.point[9].high = invalid.point[8].high;
    assert(dvm_self_store_save(&invalid, 0) == -EINVAL);
    invalid = table(0, 0);
    invalid.point[0].low = 0;
    assert(dvm_self_store_save(&invalid, 0) == -EINVAL);
}

static void test_migration(void)
{
    reset_files();
    legacy(0, 0, 3, 70, UINT32_MAX);
    legacy(0, 1, 7, 71, 0);
    legacy(1, 0, 9, 72, 5);
    struct dvm_self_table kept = table(7, 71);
    struct dvm_self_table other = table(9, 72);
    check_load(&kept, 0, rates[7]);
    check_empty(0, rates[3]);
    check_load(&other, 1, rates[9]);
    uint8_t old[2][LEGACY_SIZE], got[LEGACY_SIZE];
    read_record(paths[6], old[0], LEGACY_SIZE);
    read_record(paths[7], old[1], LEGACY_SIZE);
    struct dvm_self_table added = table(0, 3);
    assert(dvm_self_store_save(&added, 0) == 0);
    check_load(&added, 0, rates[0]);
    check_load(&kept, 0, rates[7]);
    check_load(&other, 1, rates[9]);
    read_record(paths[6], got, LEGACY_SIZE);
    assert(memcmp(got, old[0], LEGACY_SIZE) == 0);
    read_record(paths[7], got, LEGACY_SIZE);
    assert(memcmp(got, old[1], LEGACY_SIZE) == 0);
    assert(dvm_self_store_clear(0, rates[7]) == 0);
    check_empty(0, rates[7]);
    check_load(&added, 0, rates[0]);
    assert(dvm_self_store_clear(0, 0) == 0);
    check_empty(0, rates[7]);
    check_empty(0, rates[0]);
    /* Cleared bank remains authoritative even over a newer/corrupt legacy. */
    old[0][0] = 0;
    write_record(paths[6], old[0], LEGACY_SIZE);
    check_empty(0, rates[7]);
    assert(dvm_self_store_save(&added, 0) == 0);
    check_load(&added, 0, rates[0]);

    reset_files();
    legacy(0, 0, 3, 9, 0);
    assert(dvm_self_store_clear(0, rates[2]) == 0);
    kept = table(3, 9);
    check_load(&kept, 0, rates[3]);
    assert(dvm_self_store_clear(0, 0) == 0);
    check_empty(0, rates[3]);
    reset_files();
    legacy(0, 0, 3, 9, 0);
    assert(dvm_self_store_clear(0, rates[3]) == 0);
    check_empty(0, rates[3]);
    reset_files();
    legacy(0, 0, 3, 9, 0);
    read_record(paths[6], got, LEGACY_SIZE);
    dvm_put_le32(got + 12, 49960); /* Legacy can hold a non-discovered rate. */
    write_record(paths[6], got, LEGACY_SIZE);
    check_empty(0, 49960);
    assert(dvm_self_store_save(&added, 0) == 0);
    check_load(&added, 0, rates[0]);
    check_empty(0, rates[3]);
}

static void test_corruption(void)
{
    reset_files();
    struct dvm_self_table a = table(0, 0);
    struct dvm_self_table b = table(9, 9);
    assert(dvm_self_store_save(&a, 0) == 0);
    assert(dvm_self_store_save(&b, 0) == 0);
    uint8_t saved[BANK_SIZE], record[BANK_SIZE], other[BANK_SIZE];
    read_record(paths[0], saved, sizeof(saved));
    read_record(paths[1], other, sizeof(other));
    /* Recalculate CRC to exercise semantic validation. A nonzero change
     * to a still-ordered Q point can be legitimate, so test those bytes
     * as CRC damage separately below, without recalculating the CRC.
     */
    const unsigned int offsets[] = { 0, 3, 4, 5, 6, 12, 100, 104, 12 + 9 * 88 };
    for (unsigned int i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++) {
        memcpy(record, saved, sizeof(record));
        record[offsets[i]] ^= 0x7f;
        write_record(paths[0], record, sizeof(record));
        check_error(-EBADMSG, 0);
        write_record(paths[0], saved, sizeof(saved));
    }

    /* Every entry is validated, including last entry not being requested. */
    memcpy(record, other, sizeof(record));
    dvm_put_le32(record + 12 + 9 * 88 + 8, 0);
    write_record(paths[1], record, sizeof(record));
    check_error(-EBADMSG, 0);
    memcpy(record, other, sizeof(record));
    memcpy(record + 12 + 8 * 88, record + 12 + 9 * 88, 88);
    write_record(paths[1], record, sizeof(record));
    check_error(-EBADMSG, 0);
    write_record(paths[1], other, sizeof(other));
    int fd = __real_open(paths[0], O_WRONLY);
    assert(fd >= 0 && ftruncate(fd, BANK_SIZE - 1) == 0);
    assert(__real_close(fd) == 0);
    check_error(-EBADMSG, 0);
    write_record(paths[0], saved, sizeof(saved));
    fd = __real_open(paths[0], O_WRONLY | O_APPEND);
    assert(fd >= 0 && __real_write(fd, "x", 1) == 1);
    assert(__real_close(fd) == 0);
    check_error(-EBADMSG, 0);
    write_record(paths[0], saved, sizeof(saved));
    fd = __real_open(paths[0], O_WRONLY);
    uint8_t bad = saved[50] ^ 1;
    assert(pwrite(fd, &bad, 1, 50) == 1 && __real_close(fd) == 0);
    check_error(-EBADMSG, 0);
    write_record(paths[0], saved, sizeof(saved));
    dvm_put_le32(saved + 8, UINT32_MAX);
    dvm_put_le32(other + 8, 0);
    write_record(paths[0], saved, sizeof(saved));
    write_record(paths[1], other, sizeof(other));
    check_load(&b, 0, rates[9]);
    assert(dvm_self_store_save(&a, 0) == 0);
    read_record(paths[0], saved, sizeof(saved));
    assert(dvm_get_le32(saved + 8) == 1);
    dvm_put_le32(other + 8, 1);
    write_record(paths[1], other, sizeof(other));
    check_error(-EBADMSG, 0);
    dvm_put_le32(other + 8, 17);
    write_record(paths[1], other, sizeof(other));
    check_error(-EBADMSG, 0);
    dvm_put_le32(other + 8, 0);
    write_record(paths[1], other, sizeof(other));
    check_load(&b, 0, rates[9]);
    g_fstype = 0;
    check_error(-ENODEV, 0);
    g_fstype = LITTLEFS_SUPER_MAGIC;
    g_fs_error = EIO;
    check_error(-EIO, 0);
    g_fs_error = 0;
    reset_files();
    legacy(0, 0, 0, 0, 0);
    uint8_t legacy_record[LEGACY_SIZE];
    read_record(paths[6], legacy_record, sizeof(legacy_record));
    legacy_record[3] = 9;
    write_record(paths[6], legacy_record, sizeof(legacy_record));
    check_error(-EBADMSG, 0);
}

static int change(unsigned int mode, const struct dvm_self_table* value)
{
    if (mode == 1)
        return dvm_self_store_clear(0, rates[0]);
    if (mode == 2)
        return dvm_self_store_clear(0, 0);
    return dvm_self_store_save(value, 0);
}

static void fault_setup(bool migrate)
{
    reset_files();
    if (migrate) {
        legacy(0, 0, 0, 0, 0);
        return;
    }

    struct dvm_self_table a = table(0, 0);
    struct dvm_self_table b = table(9, 9);
    assert(dvm_self_store_save(&a, 0) == 0);
    assert(dvm_self_store_save(&b, 0) == 0);
}

static void test_faults(bool migrate, unsigned int mode)
{
    struct dvm_self_table value = table(0, 2);
    struct dvm_self_table a = table(0, 0);
    struct dvm_self_table b = table(9, 9);
    fault_setup(migrate);
    reset_fault();
    assert(change(mode, &value) == 0);
    unsigned int counts[NOPS];
    memcpy(counts, g_calls, sizeof(counts));
    for (int op = 0; op < NOPS; op++) {
        for (unsigned int call = 1; call <= counts[op]; call++) {
            fault_setup(migrate);
            reset_fault();
            g_fault_op = op;
            g_fault_at = call;
            int rc = change(mode, &value);
            if (rc >= 0) {
                fprintf(stderr, "missed fault migrate=%u mode=%u op=%d call=%u\n",
                    migrate, mode, op, call);
                abort();
            }

            assert(g_fd == -1);
            reset_fault();
            check_load(&a, 0, rates[0]);
            if (!migrate)
                check_load(&b, 0, rates[9]);
            assert(change(mode, &value) == 0); /* Stale temp never blocks retry. */
            if (mode == 0)
                check_load(&value, 0, rates[0]);
            else
                check_empty(0, rates[0]);
            if (!migrate && mode != 2)
                check_load(&b, 0, rates[9]);
            g_fault_cases++;
        }
    }
}

static void test_short_io(void)
{
    fault_setup(false);
    struct dvm_self_table a = table(0, 0);
    struct dvm_self_table b = table(0, 3);
    reset_fault();
    g_partial = g_read_interrupt = g_write_interrupt = g_eof_interrupt = true;
    assert(dvm_self_store_save(&b, 0) == 0);
    check_load(&b, 0, rates[0]);
    assert(!g_read_interrupt && !g_write_interrupt && !g_eof_interrupt);
    reset_fault();
    g_zero_write = true;
    assert(dvm_self_store_save(&a, 0) == -EIO);
    check_load(&b, 0, rates[0]);
    g_stage_corrupt = true;
    assert(dvm_self_store_save(&a, 0) < 0);
    reset_fault();
    check_load(&b, 0, rates[0]);
    g_fault_op = READ;
    g_fault_at = g_calls[READ] + 1;
    g_fault_errno = ENOENT;
    struct dvm_self_table got = b;
    assert(dvm_self_store_load(&got, 0, rates[0]) == -EIO);
    assert(memcmp(&got, &b, sizeof(got)) == 0);
    reset_fault();
    check_load(&b, 0, rates[0]);
}

int main(void)
{
    assert(dvm_rate_count() == RATE_COUNT);
    for (unsigned int i = 0; i < RATE_COUNT; i++) {
        uint32_t request;
        assert(dvm_rate_get(i, &request, &rates[i]) == 0);
    }

    char temp[] = "/tmp/dvm-self-store-XXXXXX";
    assert(mkdtemp(temp) != NULL);
    int cwd = __real_open(".", O_RDONLY);
    assert(cwd >= 0 && chdir(temp) == 0);
    test_rates_and_clear();
    test_migration();
    test_corruption();
    for (unsigned int mode = 0; mode < 3; mode++) {
        test_faults(false, mode);
        test_faults(true, mode);
    }

    test_short_io();
    reset_files();
    assert(fchdir(cwd) == 0 && __real_close(cwd) == 0);
    assert(rmdir(temp) == 0);
    printf("self store: PASS (894B banks, 20 exact-rate tables, legacy retained, "
           "%u injected IO failures, max %u open fd)\n",
        g_fault_cases, g_max_open);
    return 0;
}
