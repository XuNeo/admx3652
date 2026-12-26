#include "shell.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include "nshlib/nshlib.h"

_Static_assert(CONFIG_DEV_PIPE_SIZE > DVM_SHELL_INPUT_MAX,
    "DVM shell input must fit in one pipe write");
_Static_assert(DVM_COMMAND_HEADER_SIZE + DVM_SHELL_INPUT_MAX <= DVM_COMMAND_MAX,
    "DVM shell input must fit in one command");
_Static_assert(DVM_SHELL_DATA_MAX < UINT8_MAX,
    "DVM shell output length must not alias the CLOSED event");

static int shell_main(int argc, char* argv[])
{
    if (argc != 3)
        return 1;
    int in = atoi(argv[1]);
    int out = atoi(argv[2]);

    /* The endpoints are cloned nonblocking: NuttX dup2 reopens a pipe,
     * and a blocking read endpoint could wait for a writer during dup2.
     */
    if (dup2(in, STDIN_FILENO) < 0 || dup2(out, STDOUT_FILENO) < 0
        || dup2(out, STDERR_FILENO) < 0)
        return 1;
    for (int fd = 3; fd < OPEN_MAX; fd++)
        close(fd); /* Do not let NSH or its commands inherit instrument fds. */
    int nonblock = 0;
    for (int fd = 0; fd < 3; fd++) {
        if (ioctl(fd, FIONBIO, &nonblock) < 0)
            return 1;
    }
    return nsh_consolemain(1, argv);
}

static int shell_fd(const struct dvm_shell* shell)
{
    return shell->pid > 0 ? shell->output : -1;
}

bool dvm_shell_active(const struct dvm_shell* shell)
{
    return shell_fd(shell) >= 0;
}

void dvm_shell_close(struct dvm_shell* shell)
{
    if (dvm_shell_active(shell)) {
        /* On this single-core NuttX port, waking the higher-priority NSH
         * during close can let both ends see two inode references and
         * skip freeing the pipe buffer. Finish closing before NSH exits.
         */
#ifdef __NuttX__
        sched_lock();
#endif
        close(shell->output); /* Wake any blocked writer with EPIPE. */
        close(shell->input); /* Wake readline with EOF. */
#ifdef __NuttX__
        sched_unlock();
#endif
        shell->input = shell->output = -1;
        if (!shell->in_flight)
            shell->len = 0;
        shell->gap = true;
    }
}

static int shell_open(struct dvm_shell* shell)
{
    int in[2];
    int out[2];
    int ret;

    if (shell->pid > 0) {
        if (shell->output >= 0)
            return -EBUSY;
        ret = waitpid(shell->pid, NULL, WNOHANG);
        if (ret == 0)
            return -EBUSY;
        if (ret < 0 && errno != ECHILD)
            return -errno;
        shell->pid = 0;
    }

    if (pipe2(in, O_NONBLOCK) < 0)
        return -errno;
    if (pipe2(out, O_NONBLOCK) < 0) {
        ret = -errno;
        goto close_in;
    }

    /* Do not clone the DVM ends into NSH. When DVM closes them, NSH must
     * see EOF on stdin and EPIPE on writes to stdout/stderr.
     */
    if (ioctl(in[1], FIOCLEX, 0ul) < 0 || ioctl(out[0], FIOCLEX, 0ul) < 0) {
        ret = -errno;
    } else {
        char input[12];
        char output[12];
        char* argv[] = { input, output, NULL };

        /* NuttX inserts the task name at argv[0]. No file actions, hence
         * no extra spawn proxy stack. The new task redirects its own fds.
         */

        snprintf(input, sizeof(input), "%d", in[0]);
        snprintf(output, sizeof(output), "%d", out[1]);

        posix_spawnattr_t attr = {
            /* ADC polling can keep the service ready even with DATA paused. */
            .priority = CONFIG_DAQ1000_DVM_SERVICE_PRIORITY + 1,
            /* Built-in commands such as ps run on the NSH stack. */
            .stacksize = CONFIG_INIT_STACKSIZE,
        };
        ret = task_spawn("dvm_nsh", shell_main, NULL, &attr, argv, NULL);
    }

    close(out[1]);
    close(in[0]);
    if (ret > 0) {
        shell->pid = ret;
        shell->input = in[1];
        shell->output = out[0];
        return 0;
    }
    close(out[0]);
    close(in[1]);
    return ret;

close_in:
    close(in[0]);
    close(in[1]);
    return ret;
}

static int shell_input(const struct dvm_shell* shell, const uint8_t* bytes, uint8_t len)
{
    if (!dvm_shell_active(shell))
        return -EPIPE;

    /* NuttX nonblocking pipe writes can be partial. With one writer and
     * a reader that can only free space, FIONSPACE makes this all-or-none.
     */
    int room;
    if (ioctl(shell->input, FIONSPACE, &room) < 0)
        return -errno;

    if (room < len)
        return -EAGAIN;

    ssize_t n = write(shell->input, bytes, len);
    if (n == len)
        return 0;

    return n < 0 ? -errno : -EIO;
}

int dvm_shell_command(struct dvm_shell* shell, const uint8_t* body, uint8_t len)
{
    if (len < DVM_COMMAND_HEADER_SIZE || len > DVM_COMMAND_MAX)
        return -EINVAL;
    if (shell->last_len && body[1] == shell->last[1]) {
        if (len != shell->last_len || memcmp(body, shell->last, len))
            return -EINVAL;
        return 0; /* The ACK was lost; do not apply the request twice. */
    }

    uint8_t size = len - DVM_COMMAND_HEADER_SIZE;
    int ret = -EINVAL;
    switch (body[0] & DVM_CODE_MASK) {
    case DVM_CMD_SHELL_OPEN:
        if (size == 0)
            ret = shell_open(shell);
        break;
    case DVM_CMD_SHELL_INPUT:
        if (size > 0 && size <= DVM_SHELL_INPUT_MAX)
            ret = shell_input(shell, body + DVM_COMMAND_HEADER_SIZE, size);
        break;
    case DVM_CMD_SHELL_CLOSE:
        if (size == 0) {
            dvm_shell_close(shell);
            ret = 0;
        }
        break;
    }
    if (ret == 0) {
        memcpy(shell->last, body, len);
        shell->last_len = len;
    }
    return ret;
}

bool dvm_shell_pending(const struct dvm_shell* shell)
{
    return shell->len != 0;
}

bool dvm_shell_closing(const struct dvm_shell* shell)
{
    return shell->len == UINT8_MAX;
}

int dvm_shell_pollfd(const struct dvm_shell* shell)
{
    return dvm_shell_pending(shell) ? -1 : shell_fd(shell);
}

int dvm_shell_receive(struct dvm_shell* shell)
{
    int fd = dvm_shell_pollfd(shell);
    if (fd < 0)
        return 0;
    ssize_t n = read(fd, shell->data, sizeof(shell->data));
    if (n > 0) {
        shell->len = n;
    } else if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
        dvm_shell_close(shell);
        shell->len = UINT8_MAX;
    }
    return n > 0 ? (int)n : 0;
}

bool dvm_shell_output(const struct dvm_shell* shell, uint8_t* header,
    const void** data, size_t* len)
{
    if (!dvm_shell_pending(shell))
        return false;
    if (dvm_shell_closing(shell)) {
        *header = DVM_TYPE_EVENT | DVM_EVENT_SHELL_CLOSED;
        *data = NULL;
        *len = 0;
    } else {
        *header = DVM_TYPE_EVENT | DVM_EVENT_SHELL_DATA;
        *data = shell->data;
        *len = shell->len;
    }
    return true;
}

void dvm_shell_tx(struct dvm_shell* shell, bool busy)
{
    shell->in_flight = busy;
    if (!busy)
        shell->len = 0;
}

bool dvm_shell_take_gap(struct dvm_shell* shell)
{
    bool gap = shell->gap;
    shell->gap = false;
    return gap;
}
