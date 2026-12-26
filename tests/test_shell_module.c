/* Real nonblocking pipes. Fake task_spawn retains only the NSH ends. */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include "shell.h"

static int child_in = -1;
static int child_out = -1;
static int read_error;
static int spawn_count;
static bool force_full;
static bool fail_spawn;
static const pid_t fake_pid = 1234;

int __real_ioctl(int fd, unsigned long request, ...);
ssize_t __real_read(int fd, void* buf, size_t len);

int __wrap_ioctl(int fd, unsigned long request, ...)
{
    if (request == FIOCLEX)
        return __real_ioctl(fd, request);

    assert(request == FIONSPACE);
    va_list args;
    va_start(args, request);
    int* room = va_arg(args, int*);
    va_end(args);
    int used;
    /* Limit the simulated input pipe to the DAQ1000 capacity. */
    const int capacity = 32;
    assert(__real_ioctl(fd, FIONREAD, &used) == 0 && used <= capacity);
    *room = force_full ? (int)DVM_SHELL_INPUT_MAX - 1 : capacity - used;
    return 0;
}

ssize_t __wrap_read(int fd, void* buf, size_t len)
{
    if (read_error) {
        errno = read_error;
        read_error = 0;
        return -1;
    }
    return __real_read(fd, buf, len);
}

pid_t __wrap_waitpid(pid_t pid, int* status, int options)
{
    assert(pid == fake_pid && !status && options == WNOHANG);
    return child_in < 0 && child_out < 0 ? pid : 0;
}

int task_spawn(const char* name, int (*entry)(int, char**), const void* actions,
    const posix_spawnattr_t* attr, char* const argv[], char* const env[])
{
    assert(strcmp(name, "dvm_nsh") == 0 && entry && !actions && !env && !argv[2]);
    assert(attr->priority == 111 && attr->stacksize == CONFIG_INIT_STACKSIZE);
    assert(child_in < 0 && child_out < 0);
    if (fail_spawn)
        return -ENOMEM;
    child_in = dup(atoi(argv[0]));
    child_out = dup(atoi(argv[1]));
    assert(child_in >= 0 && child_out >= 0);
    spawn_count++;
    return fake_pid;
}

int nsh_consolemain(int argc, char** argv)
{
    (void)argc;
    (void)argv;
    abort();
}

static void child_exit(void)
{
    assert(close(child_in) == 0 && close(child_out) == 0);
    child_in = child_out = -1;
}

static int command(struct dvm_shell* shell, uint8_t op, uint8_t id)
{
    const uint8_t body[] = { DVM_TYPE_COMMAND | op, id };
    return dvm_shell_command(shell, body, sizeof(body));
}

static void expect_empty(struct dvm_shell* shell)
{
    uint8_t header;
    const void* data;
    size_t len;
    assert(!dvm_shell_pending(shell) && !dvm_shell_closing(shell));
    assert(!dvm_shell_output(shell, &header, &data, &len));
}

static const void* expect_output(const struct dvm_shell* shell, uint8_t event,
    size_t size)
{
    uint8_t header;
    const void* data;
    size_t len;
    assert(dvm_shell_pending(shell) && dvm_shell_pollfd(shell) < 0);
    assert(dvm_shell_output(shell, &header, &data, &len));
    assert(header == (DVM_TYPE_EVENT | event) && len == size);
    assert((data != NULL) == (size != 0));
    return data;
}

static void test_commands(void)
{
    struct dvm_shell shell = { 0 };
    assert(!dvm_shell_active(&shell) && dvm_shell_pollfd(&shell) < 0);
    assert(!dvm_shell_take_gap(&shell));
    expect_empty(&shell);
    assert(dvm_shell_receive(&shell) == 0);
    assert(command(&shell, DVM_CMD_SHELL_CLOSE, 1) == 0);
    assert(!dvm_shell_take_gap(&shell));

    fail_spawn = true;
    assert(command(&shell, DVM_CMD_SHELL_OPEN, 2) == -ENOMEM);
    assert(!dvm_shell_active(&shell));
    fail_spawn = false;
    int initial_spawns = spawn_count;
    assert(command(&shell, DVM_CMD_SHELL_OPEN, 2) == 0);
    assert(dvm_shell_active(&shell) && dvm_shell_pollfd(&shell) >= 0);
    assert(command(&shell, DVM_CMD_SHELL_OPEN, 2) == 0);
    assert(spawn_count == initial_spawns + 1);
    assert(command(&shell, DVM_CMD_SHELL_CLOSE, 2) == -EINVAL);
    assert(command(&shell, DVM_CMD_SHELL_OPEN, 3) == -EBUSY);

    uint8_t input[DVM_COMMAND_HEADER_SIZE + DVM_SHELL_INPUT_MAX] = {
        DVM_TYPE_COMMAND | DVM_CMD_SHELL_INPUT, 4
    };
    for (size_t i = DVM_COMMAND_HEADER_SIZE; i < sizeof(input); i++)
        input[i] = i * 13;
    assert(command(&shell, DVM_CMD_SHELL_INPUT, 4) == -EINVAL);
    force_full = true;
    assert(dvm_shell_command(&shell, input, sizeof(input)) == -EAGAIN);
    uint8_t bytes[sizeof(input)];
    assert(read(child_in, bytes, sizeof(bytes)) == -1 && errno == EAGAIN);
    force_full = false;
    assert(dvm_shell_command(&shell, input, sizeof(input)) == 0);
    assert(dvm_shell_command(&shell, input, sizeof(input)) == 0);
    assert(dvm_shell_command(&shell, input, sizeof(input) - 1) == -EINVAL);
    input[sizeof(input) - 1] ^= 1;
    assert(dvm_shell_command(&shell, input, sizeof(input)) == -EINVAL);
    input[sizeof(input) - 1] ^= 1;
    /* One full input fits. Reject a second request without a partial write. */
    input[1] = 5;
    assert(dvm_shell_command(&shell, input, sizeof(input)) == -EAGAIN);
    assert(read(child_in, bytes, sizeof(bytes)) == DVM_SHELL_INPUT_MAX);
    assert(memcmp(bytes, input + DVM_COMMAND_HEADER_SIZE, DVM_SHELL_INPUT_MAX) == 0);
    assert(read(child_in, bytes, sizeof(bytes)) == -1 && errno == EAGAIN);

    assert(dvm_shell_command(&shell, input, sizeof(input)) == 0);
    assert(read(child_in, bytes, sizeof(bytes)) == DVM_SHELL_INPUT_MAX);
    assert(memcmp(bytes, input + DVM_COMMAND_HEADER_SIZE, DVM_SHELL_INPUT_MAX) == 0);
    assert(command(&shell, DVM_CMD_SHELL_CLOSE, 6) == 0);
    assert(read(child_in, bytes, sizeof(bytes)) == 0);
    assert(!dvm_shell_active(&shell) && dvm_shell_take_gap(&shell));
    assert(command(&shell, DVM_CMD_SHELL_CLOSE, 6) == 0);
    assert(!dvm_shell_take_gap(&shell));
    input[1] = 7;
    assert(dvm_shell_command(&shell, input, sizeof(input)) == -EPIPE);
    assert(command(&shell, DVM_CMD_SHELL_OPEN, 8) == -EBUSY);
    child_exit();
    assert(command(&shell, DVM_CMD_SHELL_OPEN, 8) == 0);
    assert(spawn_count == initial_spawns + 2);
    dvm_shell_close(&shell);
    child_exit();
}

static void test_close_with_output(bool borrowed)
{
    struct dvm_shell shell = { 0 };
    assert(command(&shell, DVM_CMD_SHELL_OPEN, 1) == 0);
    uint8_t bytes[DVM_SHELL_DATA_MAX * 2];
    for (size_t i = 0; i < sizeof(bytes); i++)
        bytes[i] = i ^ 0x7e;
    assert(write(child_out, bytes, sizeof(bytes)) == sizeof(bytes));
    struct pollfd fd = { .fd = dvm_shell_pollfd(&shell), .events = POLLIN };
    assert(poll(&fd, 1, 0) == 1 && (fd.revents & POLLIN));
    assert(dvm_shell_receive(&shell) == DVM_SHELL_DATA_MAX);
    const void* data = expect_output(&shell, DVM_EVENT_SHELL_DATA, DVM_SHELL_DATA_MAX);
    assert(memcmp(data, bytes, DVM_SHELL_DATA_MAX) == 0);
    assert(dvm_shell_receive(&shell) == 0); /* The next pipe chunk cannot overwrite. */
    assert(expect_output(&shell, DVM_EVENT_SHELL_DATA, DVM_SHELL_DATA_MAX) == data);
    assert(memcmp(data, bytes, DVM_SHELL_DATA_MAX) == 0);
    if (borrowed)
        dvm_shell_tx(&shell, true);

    assert(command(&shell, DVM_CMD_SHELL_CLOSE, 2) == 0);
    assert(!dvm_shell_active(&shell) && !dvm_shell_closing(&shell));
    assert(dvm_shell_take_gap(&shell) && !dvm_shell_take_gap(&shell));
    child_exit();
    if (!borrowed) {
        expect_empty(&shell); /* Explicit CLOSE discards output not yet accepted by TX. */
        return;
    }

    assert(command(&shell, DVM_CMD_SHELL_OPEN, 3) == 0);
    assert(dvm_shell_active(&shell));
    assert(write(child_out, "new", 3) == 3);
    assert(dvm_shell_receive(&shell) == 0);
    assert(expect_output(&shell, DVM_EVENT_SHELL_DATA, DVM_SHELL_DATA_MAX) == data);
    assert(memcmp(data, bytes, DVM_SHELL_DATA_MAX) == 0);
    dvm_shell_tx(&shell, false);
    expect_empty(&shell);
    assert(dvm_shell_receive(&shell) == 3);
    assert(memcmp(expect_output(&shell, DVM_EVENT_SHELL_DATA, 3), "new", 3) == 0);
    dvm_shell_tx(&shell, true);
    dvm_shell_tx(&shell, false);
    dvm_shell_close(&shell);
    child_exit();
}

static void test_pipe_end(int error)
{
    struct dvm_shell shell = { 0 };
    assert(command(&shell, DVM_CMD_SHELL_OPEN, 1) == 0);
    assert(dvm_shell_receive(&shell) == 0); /* Real empty nonblocking pipe: EAGAIN. */
    read_error = EINTR;
    assert(dvm_shell_receive(&shell) == 0 && read_error == 0);
    assert(dvm_shell_active(&shell) && !dvm_shell_take_gap(&shell));
    expect_empty(&shell);

    if (error) {
        read_error = error;
    } else {
        assert(write(child_out, "last", 4) == 4);
        child_exit();
        assert(dvm_shell_receive(&shell) == 4);
        assert(memcmp(expect_output(&shell, DVM_EVENT_SHELL_DATA, 4), "last", 4) == 0);
        assert(dvm_shell_active(&shell));
        dvm_shell_tx(&shell, true);
        assert(dvm_shell_receive(&shell) == 0);
        dvm_shell_tx(&shell, false);
    }
    assert(dvm_shell_receive(&shell) == 0 && read_error == 0);
    assert(!dvm_shell_active(&shell) && dvm_shell_closing(&shell));
    assert(dvm_shell_take_gap(&shell) && !dvm_shell_take_gap(&shell));
    expect_output(&shell, DVM_EVENT_SHELL_CLOSED, 0);
    dvm_shell_tx(&shell, true);
    assert(dvm_shell_closing(&shell)); /* Dispatcher must keep UART RX blocked. */
    assert(dvm_shell_receive(&shell) == 0);
    expect_output(&shell, DVM_EVENT_SHELL_CLOSED, 0);
    dvm_shell_tx(&shell, false);
    expect_empty(&shell);
    assert(dvm_shell_receive(&shell) == 0 && !dvm_shell_take_gap(&shell));
    expect_empty(&shell); /* CLOSED is sent once. */
    if (error)
        child_exit();
    assert(command(&shell, DVM_CMD_SHELL_OPEN, 2) == 0);
    dvm_shell_close(&shell);
    child_exit();
}

int main(void)
{
    test_commands();
    test_close_with_output(false);
    test_close_with_output(true);
    test_pipe_end(0);
    test_pipe_end(EIO);
    puts("shell module: 5 scenarios passed");
    return 0;
}
