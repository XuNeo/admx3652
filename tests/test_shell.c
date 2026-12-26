/* Real service shell dispatch, framing and pipe bridge. Linux fork models
 * NuttX task_spawn and descriptor inheritance; ADC and NSH parser are absent.
 */
#include <assert.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>

#include "../src/device/dvm.c"

static bool force_full;
static bool fail_spawn;
static int protected_fd;

int __wrap_ioctl(int fd, unsigned long request, ...);
int __real_ioctl(int fd, unsigned long request, ...);

int __wrap_ioctl(int fd, unsigned long request, ...)
{
    if (request == FIOCLEX)
        return fcntl(fd, F_SETFD, FD_CLOEXEC);
    va_list args;
    va_start(args, request);
    int* value = va_arg(args, int*);
    va_end(args);
    if (request == FIONSPACE) {
        int used;
        int capacity = fcntl(fd, F_GETPIPE_SZ);
        if (capacity < 0 || __real_ioctl(fd, FIONREAD, &used) < 0)
            return -1;
        *value = force_full ? 0 : capacity - used;
        return 0;
    }
    return __real_ioctl(fd, request, value);
}

int task_spawn(const char* name, int (*entry)(int, char**), const void* actions,
    const posix_spawnattr_t* attr, char* const argv[], char* const env[])
{
    assert(!actions && !env && attr->stacksize == CONFIG_INIT_STACKSIZE && attr->priority == 111);
    if (fail_spawn)
        return -ENOMEM;
    int pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        for (int fd = 3; fd < OPEN_MAX; fd++) {
            int flags = fcntl(fd, F_GETFD);
            if (flags >= 0 && (flags & FD_CLOEXEC))
                close(fd);
        }
        char* child_argv[] = { (char*)name, argv[0], argv[1], NULL };
        _exit(entry(3, child_argv));
    }
    return pid;
}

/* Shell dispatch never enters calibration. Instrument replay/arbitration
 * below uses START, whose execution belongs to the real dvm_run tests.
 */
int dvm_cal_submit(struct dvm_calibration* cal, uint8_t op,
    const uint8_t* args, uint8_t len, uint8_t* body, uint8_t* size)
{
    (void)cal;
    (void)op;
    (void)args;
    (void)len;
    (void)body;
    (void)size;
    abort();
}

int nsh_consolemain(int argc, char** argv)
{
    assert(argc == 1 && !strcmp(argv[0], "dvm_nsh"));
    assert(protected_fd > 2 && fcntl(protected_fd, F_GETFD) == -1 && errno == EBADF);
    for (int fd = 0; fd <= 2; fd++)
        assert(!(fcntl(fd, F_GETFL) & O_NONBLOCK));
    if (write(STDOUT_FILENO, "nsh> ", 5) < 0 || write(STDERR_FILENO, "!", 1) < 0)
        return 0; /* The service may close before the banner is written. */
    uint8_t ch;
    while (read(STDIN_FILENO, &ch, 1) == 1) {
        if (write(STDOUT_FILENO, &ch, 1) < 0)
            break;
        if (ch == '\n')
            return 0; /* Model the session returning with output pending. */
    }
    return 0;
}

static void write_body(int peer, const uint8_t* body, unsigned int len, bool corrupt)
{
    uint8_t wire[2 * (DVM_COMMAND_MAX + DVM_FCS_SIZE) + 2];
    uint16_t fcs = dvm_wire_fcs16(body, len) ^ (corrupt ? 1 : 0);
    size_t size = 0;
    wire[size++] = 0x7e;
    for (unsigned int i = 0; i < len + DVM_FCS_SIZE; i++) {
        uint8_t b = i < len ? body[i] : (uint8_t)(fcs >> ((i - len) * 8));
        if (b == 0x7e || b == 0x7d) {
            wire[size++] = 0x7d;
            b ^= 0x20;
        }
        wire[size++] = b;
    }
    wire[size++] = 0x7e;
    assert(write(peer, wire, size) == (ssize_t)size);
}

/* Pump framed UART input through the real link and dispatcher. The service
 * loop's polling order is covered separately; no admission gate is duplicated.
 */
static void receive_pending_body(struct service* s)
{
    for (unsigned int i = 0; i < 8; i++) {
        struct pollfd uart;
        struct pollfd shell;
        int timeout = dvm_link_poll(&s->link, &uart, &shell, 1);
        assert(poll(&uart, 1, 0) >= 0);
        if (!uart.revents && timeout != 0)
            return;
        struct request cmd;
        int len = dvm_link_receive(&s->link, uart.revents, 0, cmd.body);
        assert(len >= 0);
        if (len) {
            cmd.len = len;
            receive_command(s, &cmd);
            return;
        }
        if (!(uart.revents & POLLIN))
            return;
    }
    assert(!"UART fixture failed to consume the command");
}

static void receive_body(struct service* s, int peer, const uint8_t* body, unsigned int len, bool corrupt)
{
    write_body(peer, body, len, corrupt);
    receive_pending_body(s);
}

/* Transport emits trailing delimiters on this already-synchronized link. */
static size_t read_frame(int peer, uint8_t* bytes)
{
    size_t used = 0;
    for (;;) {
        struct pollfd ready = { .fd = peer, .events = POLLIN };
        assert(poll(&ready, 1, 1000) == 1);
        uint8_t byte;
        assert(read(peer, &byte, 1) == 1);
        if (byte == 0x7e)
            break;
        if (byte == 0x7d) {
            assert(read(peer, &byte, 1) == 1);
            byte ^= 0x20;
            assert(byte == 0x7e || byte == 0x7d);
        }
        assert(used < DVM_SHELL_DATA_MAX + 1 + DVM_FCS_SIZE);
        bytes[used++] = byte;
    }
    assert(used > DVM_FCS_SIZE);
    assert(dvm_wire_fcs16(bytes, used - 2) == dvm_get_le16(bytes + used - 2));
    return used - 2;
}

static size_t transmit_frame(struct service* s, int peer, uint8_t* bytes)
{
    assert(!dvm_transport_tx_busy(&s->link.transport));
    assert(dvm_link_transmit(&s->link, 0) == 0 && dvm_transport_tx_busy(&s->link.transport));
    uint8_t type = s->link.transport.tx_head[0];
    bool shell_frame = type == (DVM_TYPE_EVENT | DVM_EVENT_SHELL_DATA)
        || type == (DVM_TYPE_EVENT | DVM_EVENT_SHELL_CLOSED);
    if (shell_frame) {
        assert(s->link.shell.in_flight && dvm_shell_pending(&s->link.shell));
        assert(dvm_shell_pollfd(&s->link.shell) == -1);
        uint8_t header;
        const void* data;
        size_t len;
        assert(dvm_shell_output(&s->link.shell, &header, &data, &len));
        assert(header == s->link.transport.tx_head[0] && data == s->link.transport.tx_data);
        assert(len == s->link.transport.tx_data_len);
        uint8_t held[DVM_SHELL_DATA_MAX];
        if (len)
            memcpy(held, data, len);
        assert(dvm_link_receive(&s->link, 0, POLLIN, bytes) == 0);
        assert(dvm_link_transmit(&s->link, 0) == 0);
        assert(s->link.shell.in_flight);
        if (len)
            assert(!memcmp(held, data, len));
    }
    for (unsigned int i = 0; dvm_transport_tx_busy(&s->link.transport); i++) {
        assert(i < 8);
        struct pollfd ready = { .fd = dvm_transport_fd(&s->link.transport), .events = POLLOUT };
        assert(poll(&ready, 1, 1000) == 1 && (ready.revents & POLLOUT));
        assert(dvm_link_transmit(&s->link, ready.revents) == 0);
    }
    assert(dvm_link_idle(&s->link));
    if (shell_frame)
        assert(!dvm_shell_pending(&s->link.shell) && !s->link.shell.in_flight);
    return read_frame(peer, bytes);
}

static void command(struct service* s, int peer, uint8_t op, uint8_t id,
    const char* bytes, unsigned int len, unsigned int expected)
{
    struct request cmd = { { DVM_TYPE_COMMAND | op, id }, DVM_COMMAND_HEADER_SIZE + len };
    if (len > 0)
        memcpy(cmd.body + DVM_COMMAND_HEADER_SIZE, bytes, len);
    assert(!s->link.immediate[0]);
    receive_body(s, peer, cmd.body, cmd.len, false);
    uint8_t reply_body[DVM_SHELL_DATA_MAX + 1 + DVM_FCS_SIZE];
    assert(transmit_frame(s, peer, reply_body) == DVM_RESPONSE_HEADER_SIZE);
    assert(reply_body[0] == (DVM_TYPE_RESPONSE | expected) && reply_body[1] == id);
}

static size_t receive_event(struct service* s, int peer, uint8_t event, uint8_t* bytes)
{
    if (!dvm_shell_pending(&s->link.shell)) {
        struct pollfd ready = { .fd = dvm_shell_pollfd(&s->link.shell), .events = POLLIN };
        assert(poll(&ready, 1, 1000) == 1);
        assert(dvm_link_receive(&s->link, 0, ready.revents, bytes) == 0);
    }
    assert(dvm_shell_pending(&s->link.shell));
    size_t len = transmit_frame(s, peer, bytes);
    assert(bytes[0] == (DVM_TYPE_EVENT | event));
    return len - 1;
}

static void test_closed_shell(void)
{
    struct dvm_shell shell = { 0 };
    const uint8_t open[] = { DVM_TYPE_COMMAND | DVM_CMD_SHELL_OPEN, 5 };
    assert(dvm_shell_command(&shell, open, 1) == -EINVAL);
    assert(dvm_shell_command(&shell, open, DVM_COMMAND_MAX + 1) == -EINVAL);

    /* A zero-initialized session must not read the service's stdin (fd 0). */
    int in[2];
    assert(pipe(in) == 0);
    int old_stdin = dup(STDIN_FILENO);
    assert(old_stdin >= 0);
    assert(dup2(in[0], STDIN_FILENO) == STDIN_FILENO);
    assert(write(in[1], "x", 1) == 1);
    assert(dvm_shell_receive(&shell) == 0 && !dvm_shell_pending(&shell));
    char ch;
    assert(read(STDIN_FILENO, &ch, 1) == 1 && ch == 'x');
    assert(dup2(old_stdin, STDIN_FILENO) == STDIN_FILENO);
    close(old_stdin);
    close(in[0]);
    close(in[1]);
}

int main(void)
{
    struct service s = { 0 };
    int uart[2];
    uint8_t body[2 * (DVM_SHELL_DATA_MAX + 3)];
    signal(SIGPIPE, SIG_IGN);
    test_closed_shell();
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, uart) == 0);
    s.link.transport.fd = uart[0];
    protected_fd = uart[0];

    /* A good FCS alone does not make a valid request. */
    const uint8_t open[] = { DVM_TYPE_COMMAND | DVM_CMD_SHELL_OPEN, 99 };
    const uint8_t event[] = { DVM_TYPE_EVENT | DVM_EVENT_SHELL_CLOSED };
    const uint8_t response_frame[] = { DVM_TYPE_RESPONSE | DVM_RESULT_OK, 99 };
    const uint8_t get[] = { DVM_TYPE_COMMAND | DVM_CMD_GET, 99 };
    receive_body(&s, uart[1], open, sizeof(open), true);
    receive_body(&s, uart[1], open, 1, false);
    receive_body(&s, uart[1], event, sizeof(event), false);
    receive_body(&s, uart[1], response_frame, sizeof(response_frame), false);
    assert(!dvm_shell_active(&s.link.shell) && !s.link.immediate[0] && !s.link.reply_len);
    receive_body(&s, uart[1], get, sizeof(get), false);
    assert(s.link.reply_len == DVM_RESPONSE_MAX && s.link.reply[0] == DVM_TYPE_RESPONSE && s.link.reply[1] == 99);
    write_body(uart[1], open, sizeof(open), false);
    receive_pending_body(&s);
    assert(s.link.reply_len == DVM_RESPONSE_MAX && !s.link.immediate[0] && !dvm_shell_active(&s.link.shell));
    assert(transmit_frame(&s, uart[1], body) == DVM_RESPONSE_MAX && body[1] == 99);
    receive_pending_body(&s);
    assert(transmit_frame(&s, uart[1], body) == DVM_RESPONSE_HEADER_SIZE);
    assert(body[0] == DVM_TYPE_RESPONSE && body[1] == 99);
    command(&s, uart[1], DVM_CMD_SHELL_CLOSE, 98, NULL, 0, DVM_RESULT_OK);
    assert(waitpid(s.link.shell.pid, NULL, 0) == s.link.shell.pid);

    fail_spawn = true;
    command(&s, uart[1], DVM_CMD_SHELL_OPEN, 99, NULL, 0, DVM_RESULT_FAILED);
    fail_spawn = false;
    for (uint8_t id = 0; id < 60; id += 10) {
        s.link.gap = false;
        dvm_link_pause(&s.link, id == 20);
        s.config.flags = id == 10 ? DVM_CONFIG_RUN : 0;
        s.state = id == 10 ? MEASURING : IDLE;
        command(&s, uart[1], DVM_CMD_SHELL_OPEN, id, NULL, 0, DVM_RESULT_OK);
        pid_t worker = s.link.shell.pid;
        int input = s.link.shell.input;
        int output = s.link.shell.output;
        assert(worker != getpid() && worker > 0 && dvm_shell_active(&s.link.shell));
        command(&s, uart[1], DVM_CMD_SHELL_OPEN, id, NULL, 0, DVM_RESULT_OK);
        command(&s, uart[1], DVM_CMD_SHELL_OPEN, id + 1, NULL, 0, DVM_RESULT_BUSY);
        size_t banner = 0;
        while (banner < 6) {
            size_t n = receive_event(&s, uart[1], DVM_EVENT_SHELL_DATA, body);
            assert(n && n <= 6 - banner && !memcmp(body + 1, "nsh> !" + banner, n));
            banner += n;
        }
        command(&s, uart[1], DVM_CMD_SHELL_INPUT, id + 2, NULL, 0, DVM_RESULT_INVALID);
        force_full = true;
        command(&s, uart[1], DVM_CMD_SHELL_INPUT, id + 2, "lost", 4, DVM_RESULT_BUSY);
        force_full = false;
        command(&s, uart[1], DVM_CMD_SHELL_INPUT, id + 3, "\x7d\x7e", 2, DVM_RESULT_OK);

        /* Change instrument replay slots while waiting for the INPUT ACK.
         * Leave START pending: this endpoint fixture never executes hardware.
         */
        const uint8_t start[] = { DVM_TYPE_COMMAND | DVM_CMD_START, id + 7 };
        receive_body(&s, uart[1], start, sizeof(start), false);
        assert(s.op == DVM_CMD_START);
        receive_body(&s, uart[1], start, sizeof(start), false);
        assert(!s.link.immediate[0] && !s.link.reply_len);
        receive_body(&s, uart[1], get, sizeof(get), false);
        assert(s.link.immediate[0] == (DVM_TYPE_RESPONSE | DVM_RESULT_BUSY));
        assert(s.link.immediate[1] == get[1]);
        assert(transmit_frame(&s, uart[1], body) == DVM_RESPONSE_HEADER_SIZE);
        assert(body[0] == (DVM_TYPE_RESPONSE | DVM_RESULT_BUSY) && body[1] == get[1]);
        const struct request last = { { DVM_TYPE_COMMAND | DVM_CMD_SET, 1 }, 2 };
        s.last = last;
        s.link.reply[0] = DVM_TYPE_RESPONSE | DVM_RESULT_FAILED;
        s.link.reply[1] = 1;
        s.link.reply_len = DVM_RESPONSE_HEADER_SIZE;
        const uint8_t retry[] = { DVM_TYPE_COMMAND | DVM_CMD_SHELL_INPUT, id + 3, 0x7d, 0x7e };
        write_body(uart[1], retry, sizeof(retry), false);
        receive_pending_body(&s);
        assert(!s.link.immediate[0]);
        assert(transmit_frame(&s, uart[1], body) == DVM_RESPONSE_HEADER_SIZE);
        assert(body[0] == (DVM_TYPE_RESPONSE | DVM_RESULT_FAILED) && body[1] == 1);
        receive_pending_body(&s);
        assert(transmit_frame(&s, uart[1], body) == DVM_RESPONSE_HEADER_SIZE);
        assert(body[0] == DVM_TYPE_RESPONSE && body[1] == id + 3);
        command(&s, uart[1], DVM_CMD_SHELL_INPUT, id + 3, "x", 1, DVM_RESULT_INVALID);
        assert(s.op == DVM_CMD_START && !s.link.reply_len);
        assert(s.last.len == last.len && !memcmp(s.last.body, last.body, last.len));
        s.op = 0;

        size_t echoed = 0;
        while (echoed < 2) {
            size_t n = receive_event(&s, uart[1], DVM_EVENT_SHELL_DATA, body);
            assert(n && n <= 2 - echoed && !memcmp(body + 1, "\x7d\x7e" + echoed, n));
            echoed += n;
        }
        /* Max-size INPUT is split across two UART reads after HDLC escaping. */
        char escaped[DVM_SHELL_INPUT_MAX];
        memset(escaped, 0x7e, sizeof(escaped));
        command(&s, uart[1], DVM_CMD_SHELL_INPUT, id + 8, escaped, sizeof(escaped), DVM_RESULT_OK);
        echoed = 0;
        while (echoed < sizeof(escaped)) {
            size_t n = receive_event(&s, uart[1], DVM_EVENT_SHELL_DATA, body);
            assert(n && n <= sizeof(escaped) - echoed);
            assert(!memcmp(body + 1, escaped + echoed, n));
            echoed += n;
        }
        if (id % 20 == 0) {
            command(&s, uart[1], DVM_CMD_SHELL_INPUT, id + 4, "\n", 1, DVM_RESULT_OK);
            assert(receive_event(&s, uart[1], DVM_EVENT_SHELL_DATA, body) == 1 && body[1] == '\n');
            assert(receive_event(&s, uart[1], DVM_EVENT_SHELL_CLOSED, body) == 0);
            command(&s, uart[1], DVM_CMD_SHELL_INPUT, id + 4, "\n", 1, DVM_RESULT_OK);
            command(&s, uart[1], DVM_CMD_SHELL_INPUT, id + 5, "x", 1, DVM_RESULT_FAILED);
        } else {
            command(&s, uart[1], DVM_CMD_SHELL_CLOSE, id + 4, NULL, 0, DVM_RESULT_OK);
            command(&s, uart[1], DVM_CMD_SHELL_CLOSE, id + 4, NULL, 0, DVM_RESULT_OK);
        }
        int status;
        assert(waitpid(worker, &status, 0) == worker && WIFEXITED(status) && WEXITSTATUS(status) == 0);
        assert(fcntl(input, F_GETFD) == -1 && fcntl(output, F_GETFD) == -1);
        assert(!dvm_shell_active(&s.link.shell) && s.link.gap);
        assert(!dvm_shell_take_gap(&s.link.shell));
        assert(s.link.paused == (id == 20) && (s.state == MEASURING) == (id == 10));
        assert(!s.link.reply_len && !s.op);
    }
    close(uart[0]);
    close(uart[1]);
    puts("shell: fd isolation, retries, busy, framing and six lifecycle cycles PASS");
}
