#include "dac.h"

#include <debug.h>
#include <errno.h>
#include <fcntl.h>
#include <nuttx/analog/dac.h>
#include <unistd.h>

#include "log.h"

#define error(format, ...) dvmerror("dac", format, ##__VA_ARGS__)
#define debug(format, ...) dvmdebug("dac", format, ##__VA_ARGS__)

/* Last close shuts down the AD5121 output. Keep one device reference for
 * the measurement service instead of opening a descriptor on each SET. */
static int g_dac_fd = -1;

int dvm_dac_set_value(uint8_t data)
{
    if (g_dac_fd < 0) {
        g_dac_fd = open("/dev/dac0", O_WRONLY | O_CLOEXEC);
        if (g_dac_fd < 0) {
            error("dac open failed: %d\n", errno);
            return -errno;
        }
    }

    struct dac_msg_s msg;
    msg.am_channel = 0;
    msg.am_data = data;
    ssize_t wr = write(g_dac_fd, &msg, sizeof(msg));
    if (wr != sizeof(msg)) {
        int ret = wr < 0 ? -errno : -EIO;
        error("dac write failed: %d\n", -ret);
        return ret;
    }

    debug("dac write: %u\n", data);
    return OK;
}

void dvm_dac_deinitialize(void)
{
    if (g_dac_fd >= 0) {
        close(g_dac_fd);
        g_dac_fd = -1;
    }
}
