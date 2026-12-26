#include "store_io.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/statfs.h>
#include <unistd.h>

union dvm_cal_store_scratch g_dvm_cal_store_scratch;

int dvm_store_mount(void)
{
    struct statfs fs = { 0 };
    if (statfs(DVM_STORE_DIR, &fs) < 0)
        return -errno;
    return fs.f_type == LITTLEFS_SUPER_MAGIC ? 0 : -ENODEV;
}

static int transfer(int fd, uint8_t* p, size_t size, bool writing)
{
    while (size) {
        ssize_t n = writing ? write(fd, p, size) : read(fd, p, size);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -errno;
        }
        if (!n)
            return writing ? -EIO : -EBADMSG;
        p += n;
        size -= n;
    }
    return 0;
}

int dvm_store_read(int fd, void* buffer, size_t size)
{
    return transfer(fd, buffer, size, false);
}

int dvm_store_eof(int fd)
{
    uint8_t extra;
    ssize_t n;
    do {
        n = read(fd, &extra, 1);
    } while (n < 0 && errno == EINTR);
    if (n < 0)
        return -errno;
    return n == 0 ? 0 : -EBADMSG;
}

int dvm_store_close(int fd, int result)
{
    if (close(fd) < 0 && result == 0)
        result = -errno;
    return result == -ENOENT ? -EIO : result;
}

int dvm_store_latest(int first, uint32_t seq0, int second, uint32_t seq1)
{
    if (first < 0 && first != -ENOENT)
        return first;
    if (second < 0 && second != -ENOENT)
        return second;
    if (first == -ENOENT)
        return second == -ENOENT ? DVM_STORE_EMPTY : 1;
    if (second == -ENOENT)
        return 0;
    uint32_t diff = seq1 - seq0;
    if (diff != 1 && diff != UINT32_MAX)
        return -EBADMSG;
    return diff == 1 ? 1 : 0;
}

int dvm_store_stage(const char* path, size_t size, bool first)
{
    int fd = open(path, O_WRONLY | (first ? O_CREAT | O_TRUNC : O_APPEND), 0600);
    if (fd < 0)
        return -errno;
    int ret = transfer(fd, g_dvm_cal_store_scratch.bytes, size, true);
    if (ret == 0 && fsync(fd) < 0)
        ret = -errno;
    return dvm_store_close(fd, ret);
}

int dvm_store_publish(const char* temp, const char* target)
{
    /* NuttX VFS may unlink the rename destination first. Publish to an
     * empty name, leaving the current slot untouched on failure.
     */
    if (unlink(target) < 0 && errno != ENOENT)
        return -errno;
    return rename(temp, target) < 0 ? -errno : 0;
}
