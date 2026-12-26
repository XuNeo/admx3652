/* Real link, transport and Shell, with a POSIX PTY and nonblocking pipes.
 * Only device lookup, the NSH task, and UART read/write faults are simulated.
 */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include "link.h"

#define MAX_DATA_BODY (DVM_DATA_HEADER_SIZE + DVM_RECORD_SIZE * DVM_BATCH_RECORDS)
#define HDLC_FLAG 0x7e
#define HDLC_ESCAPE 0x7d

static int master = -1;
static int uart_fd = -1;
static int child_in = -1;
static int child_out = -1;
static const pid_t fake_pid = 1234;
static unsigned int uart_reads;
static unsigned int uart_writes;
static size_t write_limit;
static int write_error;
static int read_error;
static bool fail_open;
static bool force_full;
static unsigned int close_calls;
static const struct dvm_link* closing_link;
static const uint8_t* closing_loan;
static int closing_shell_fd = -1;

int __real_open(const char* path, int flags, ...);
int __real_close(int fd);
int __real_ioctl(int fd, unsigned long request, ...);
ssize_t __real_read(int fd, void* buf, size_t len);
ssize_t __real_write(int fd, const void* buf, size_t len);

int __wrap_open(const char* path, int flags, ...)
{
    assert(!strcmp(path, "/dev/ttyS0") && master >= 0);
    if (fail_open) {
        errno = ENOENT;
        return -1;
    }
    uart_fd = __real_open(ptsname(master), flags);
    return uart_fd;
}

int __wrap_close(int fd)
{
    close_calls++;
    if (closing_link && fd == uart_fd) {
        if (closing_loan) {
            assert(dvm_link_borrowed(closing_link));
            assert(closing_link->transport.tx_data == closing_loan);
        }
        if (closing_shell_fd >= 0)
            assert(fcntl(closing_shell_fd, F_GETFD) >= 0);
    }
    return __real_close(fd);
}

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
    int capacity = fcntl(fd, F_GETPIPE_SZ);
    assert(capacity > 0 && __real_ioctl(fd, FIONREAD, &used) == 0);
    *room = force_full ? 0 : capacity - used;
    return 0;
}

ssize_t __wrap_read(int fd, void* buf, size_t len)
{
    if (fd == uart_fd) {
        uart_reads++;
        if (read_error) {
            errno = read_error;
            return -1;
        }
    }
    return __real_read(fd, buf, len);
}

ssize_t __wrap_write(int fd, const void* buf, size_t len)
{
    if (fd == uart_fd) {
        uart_writes++;
        if (write_error) {
            errno = write_error;
            return -1;
        }
        if (write_limit && len > write_limit)
            len = write_limit;
    }
    return __real_write(fd, buf, len);
}

pid_t __wrap_waitpid(pid_t pid, int* status, int options)
{
    assert(pid == fake_pid && !status && options == WNOHANG);
    return child_in < 0 && child_out < 0 ? pid : 0;
}

int task_spawn(const char* name, int (*entry)(int, char**), const void* actions,
    const posix_spawnattr_t* attr, char* const argv[], char* const env[])
{
    assert(!strcmp(name, "dvm_nsh") && entry && !actions && !env && !argv[2]);
    assert(attr->priority == 111 && attr->stacksize == CONFIG_INIT_STACKSIZE);
    assert(child_in < 0 && child_out < 0);
    child_in = dup(atoi(argv[0]));
    child_out = dup(atoi(argv[1]));
    assert(child_in >= 0 && child_out >= 0);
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

static void setup(struct dvm_link* l)
{
    assert(master < 0 && uart_fd < 0);
    master = posix_openpt(O_RDWR | O_NONBLOCK | O_NOCTTY);
    assert(master >= 0 && grantpt(master) == 0 && unlockpt(master) == 0);
    assert(dvm_link_open(l) == 0);
    uart_reads = uart_writes = 0;
}

static void teardown(struct dvm_link* l)
{
    struct pollfd uart, shell;
    dvm_link_poll(l, &uart, &shell, 50);
    closing_link = l;
    closing_shell_fd = shell.fd;
    dvm_link_close(l);
    closing_link = NULL;
    closing_loan = NULL;
    closing_shell_fd = -1;
    assert(!dvm_link_borrowed(l) && dvm_link_idle(l));
    const unsigned int closed = close_calls;
    dvm_link_close(l);
    assert(close_calls == closed);
    assert(fcntl(uart_fd, F_GETFD) < 0 && errno == EBADF);
    if (shell.fd >= 0)
        assert(fcntl(shell.fd, F_GETFD) < 0 && errno == EBADF);
    uart_fd = -1;
    if (child_in >= 0)
        child_exit();
    assert(close(master) == 0);
    master = -1;
    write_error = read_error = 0;
    write_limit = 0;
}

static size_t encode_command(uint8_t* out, const uint8_t* body, size_t len)
{
    uint8_t bytes[DVM_COMMAND_MAX + DVM_FCS_SIZE];
    memcpy(bytes, body, len);
    dvm_put_le16(bytes + len, dvm_wire_fcs16(body, len));
    size_t count = 0;
    out[count++] = HDLC_FLAG;
    for (size_t i = 0; i < len + DVM_FCS_SIZE; ++i) {
        uint8_t byte = bytes[i];
        if (byte == HDLC_FLAG || byte == HDLC_ESCAPE) {
            out[count++] = HDLC_ESCAPE;
            byte ^= 0x20;
        }
        out[count++] = byte;
    }
    out[count++] = HDLC_FLAG;
    return count;
}

static void queue_commands(uint8_t op, uint8_t id, uint8_t second_op, uint8_t second_id)
{
    const uint8_t first[] = { DVM_TYPE_COMMAND | op, id };
    const uint8_t second[] = { DVM_TYPE_COMMAND | second_op, second_id };
    uint8_t bytes[2 * (2 + (DVM_RESPONSE_HEADER_SIZE + DVM_FCS_SIZE) * 2)];
    size_t len = encode_command(bytes, first, sizeof(first));
    if (second_op)
        len += encode_command(bytes + len, second, sizeof(second));
    assert(write(master, bytes, len) == (ssize_t)len);
}

static void expect_frame(const uint8_t* expected, size_t len)
{
    uint8_t decoded[MAX_DATA_BODY + DVM_FCS_SIZE];
    size_t count = 0;
    bool escape = false;
    for (;;) {
        uint8_t byte;
        struct pollfd pfd = { .fd = master, .events = POLLIN };
        assert(poll(&pfd, 1, 250) == 1 && (pfd.revents & POLLIN));
        assert(read(master, &byte, 1) == 1);
        if (byte == HDLC_FLAG) {
            if (count)
                break;
        } else if (byte == HDLC_ESCAPE && !escape) {
            escape = true;
        } else {
            assert(count < sizeof(decoded));
            decoded[count++] = byte ^ (escape ? 0x20 : 0);
            escape = false;
        }
    }
    assert(!escape && count == len + DVM_FCS_SIZE && !memcmp(decoded, expected, len));
    assert(dvm_get_le16(decoded + len) == dvm_wire_fcs16(decoded, len));
}

static void flush_in_flight(struct dvm_link* l)
{
    struct pollfd uart, shell;
    for (unsigned int i = 0; i < 2 * (MAX_DATA_BODY + DVM_FCS_SIZE) + 1; i++) {
        dvm_link_poll(l, &uart, &shell, 50);
        if (!(uart.events & POLLOUT))
            return;
        assert(poll(&uart, 1, 250) == 1 && (uart.revents & POLLOUT));
        assert(dvm_link_transmit(l, uart.revents) == 0);
    }
    abort();
}

static void expect_ack(uint8_t result, uint8_t id)
{
    const uint8_t response[] = { DVM_TYPE_RESPONSE | result, id };
    expect_frame(response, sizeof(response));
}

static int shell_command(struct dvm_link* l, uint8_t op, uint8_t id)
{
    const uint8_t command[] = { DVM_TYPE_COMMAND | op, id };
    return dvm_link_shell(l, command, sizeof(command));
}

static void test_rx_gating(void)
{
    struct dvm_link l;
    struct pollfd uart, shell;
    uint8_t cmd[DVM_COMMAND_MAX];
    setup(&l);
    assert(dvm_link_poll(&l, &uart, &shell, 37) == 37);
    assert(uart.fd == uart_fd && uart.events == POLLIN && shell.fd == -1);
    queue_commands(DVM_CMD_GET, HDLC_ESCAPE, DVM_CMD_START, HDLC_FLAG);
    assert(poll(&uart, 1, 250) == 1 && (uart.revents & POLLIN));

    /* ADC handling may fill reply after poll but before receive. */
    l.reply[0] = DVM_TYPE_RESPONSE;
    l.reply[1] = 10;
    l.reply_len = 2;
    assert(dvm_link_receive(&l, uart.revents, 0, cmd) == 0 && uart_reads == 0);
    assert(dvm_link_poll(&l, &uart, &shell, 37) == 0 && !uart.events);
    assert(dvm_link_idle(&l)); /* Queued control isn't a TX loan. */
    assert(dvm_link_transmit(&l, 0) == 0 && !l.reply_len);
    l.reply[1] = 99; /* Transport accepted a copy. */
    flush_in_flight(&l);
    expect_ack(DVM_RESULT_OK, 10);
    assert(dvm_link_receive(&l, POLLIN, 0, cmd) == 2);
    assert(cmd[0] == (DVM_TYPE_COMMAND | DVM_CMD_GET) && cmd[1] == HDLC_ESCAPE);
    assert(uart_reads == 1);
    l.immediate[0] = DVM_TYPE_RESPONSE | DVM_RESULT_BUSY;
    l.immediate[1] = 11;
    assert(dvm_link_receive(&l, POLLIN, 0, cmd) == 0 && uart_reads == 1);
    assert(dvm_link_transmit(&l, 0) == 0 && !l.immediate[0]);
    assert(dvm_link_poll(&l, &uart, &shell, 37) == 0);
    assert(uart.events == (POLLIN | POLLOUT));
    assert(dvm_link_receive(&l, 0, 0, cmd) == 2);
    assert(cmd[0] == (DVM_TYPE_COMMAND | DVM_CMD_START) && cmd[1] == HDLC_FLAG);
    assert(uart_reads == 1);
    flush_in_flight(&l);
    expect_ack(DVM_RESULT_BUSY, 11);
    read_error = EINTR;
    assert(dvm_link_receive(&l, POLLIN, 0, cmd) == 0);
    read_error = EBADF;
    assert(dvm_link_receive(&l, POLLIN, 0, cmd) == -EBADF);
    assert(dvm_link_receive(&l, POLLERR | POLLIN, 0, cmd) == -EIO && uart_reads == 3);
    teardown(&l);
}

static void test_data_loan(void)
{
    struct dvm_link l;
    struct pollfd uart, shell;
    struct adc_msg_s records[DVM_BATCH_RECORDS];
    struct dvm_acquisition_span span = { .records = records, .count = DVM_BATCH_RECORDS, .sequence = 0x7d7e };
    uint8_t expected[MAX_DATA_BODY] = { DVM_DATA_VOLTAGE | DVM_DATA_GAP, 0xc1, HDLC_FLAG, HDLC_ESCAPE };
    assert(sizeof(records) == DVM_BATCH_RECORDS * DVM_RECORD_SIZE);
    memset(records, HDLC_ESCAPE, sizeof(records));
    memcpy(expected + DVM_DATA_HEADER_SIZE, records, sizeof(records));
    setup(&l);
    assert(dvm_link_enabled(&l));
    dvm_link_data(&l, &span, 1, false);
    assert(dvm_link_borrowed(&l) && !dvm_link_idle(&l));
    dvm_link_pause(&l, true);
    assert(dvm_link_idle(&l) && l.gap && !dvm_link_enabled(&l));
    dvm_link_pause(&l, false);
    dvm_link_data(&l, &span, expected[1], true);
    span.sequence = 0;
    assert(dvm_link_poll(&l, &uart, &shell, 37) == 0);
    assert(dvm_link_transmit(&l, 0) == 0 && !l.gap);
    assert(l.transport.tx_data == (const uint8_t*)records);
    assert(dvm_link_poll(&l, &uart, &shell, 37) == 37);
    assert(uart.events == (POLLIN | POLLOUT) && uart_writes == 0);
    assert(dvm_link_transmit(&l, 0) == 0 && uart_writes == 0);
    write_error = EAGAIN;
    assert(dvm_link_transmit(&l, POLLOUT) == 0 && dvm_link_borrowed(&l));
    write_error = 0;
    write_limit = 5;
    assert(dvm_link_transmit(&l, POLLOUT) == 0 && dvm_link_borrowed(&l));
    dvm_link_pause(&l, true);
    assert(dvm_link_borrowed(&l) && !dvm_link_enabled(&l));
    /* Queue a reply mid-frame. Finishing DATA must not also accept it. */
    l.reply[0] = DVM_TYPE_RESPONSE;
    l.reply[1] = 5;
    l.reply_len = 2;
    l.gap = true;
    flush_in_flight(&l);
    assert(dvm_link_idle(&l) && l.reply_len == 2 && l.gap);
    expect_frame(expected, sizeof(expected));
    assert(dvm_link_transmit(&l, 0) == 0);
    flush_in_flight(&l);
    expect_ack(DVM_RESULT_OK, 5);
    dvm_link_pause(&l, false);
    span.count = 1;
    dvm_link_data(&l, &span, 1, false);
    assert(dvm_link_transmit(&l, 0) == 0 && !l.gap);
    flush_in_flight(&l);
    assert(!dvm_link_borrowed(&l));
    const uint8_t raw[] = { DVM_DATA_GAP, 1, 0, 0, 0x7d, 0x7d, 0x7d, 0x7d, 0x7d };
    expect_frame(raw, sizeof(raw));
    dvm_link_data(&l, &span, 1, false);
    assert(dvm_link_transmit(&l, 0) == 0);
    write_error = EPIPE;
    assert(dvm_link_transmit(&l, POLLOUT) == -EPIPE && dvm_link_borrowed(&l));
    closing_loan = (const uint8_t*)records;
    teardown(&l); /* Fatal TX only releases the loan via close. */
}

static void open_shell(struct dvm_link* l, uint8_t id)
{
    assert(shell_command(l, DVM_CMD_SHELL_OPEN, id) == 0);
    assert(!dvm_link_enabled(l));
    assert(dvm_link_transmit(l, 0) == 0);
    flush_in_flight(l);
    expect_ack(DVM_RESULT_OK, id);
}

static void test_shell_eof(void)
{
    struct dvm_link l;
    struct pollfd uart, shell;
    uint8_t cmd[DVM_COMMAND_MAX];
    uint8_t output[1 + DVM_SHELL_DATA_MAX] = { DVM_TYPE_EVENT | DVM_EVENT_SHELL_DATA };
    struct adc_msg_s record = { 0 };
    const struct dvm_acquisition_span span = { .records = &record, .count = 1 };
    memset(output + 1, HDLC_FLAG, DVM_SHELL_DATA_MAX);
    setup(&l);
    dvm_link_data(&l, &span, 0, false);
    open_shell(&l, 20);
    assert(!dvm_link_borrowed(&l) && l.gap); /* Successful OPEN dropped pending DATA. */

    assert(write(child_out, output + 1, DVM_SHELL_DATA_MAX) == DVM_SHELL_DATA_MAX);
    const uint8_t tail[] = { 'x', 'y' };
    assert(write(child_out, tail, sizeof(tail)) == (ssize_t)sizeof(tail));
    child_exit();
    assert(dvm_link_poll(&l, &uart, &shell, 51) == 51 && shell.fd >= 0);
    assert(poll(&shell, 1, 250) == 1 && (shell.revents & POLLIN));
    assert(dvm_link_receive(&l, 0, shell.revents, cmd) == 0);
    assert(dvm_link_poll(&l, &uart, &shell, 51) == 0 && shell.fd < 0);

    /* Control replies win over pending shell bytes, without reopening the pipe read. */
    l.reply[0] = DVM_TYPE_RESPONSE;
    l.reply[1] = 21;
    l.reply_len = 2;
    l.immediate[0] = DVM_TYPE_RESPONSE | DVM_RESULT_BUSY;
    l.immediate[1] = 22;
    assert(dvm_link_transmit(&l, 0) == 0);
    flush_in_flight(&l);
    assert(l.immediate[0] && dvm_link_idle(&l));
    expect_ack(DVM_RESULT_OK, 21);
    assert(dvm_link_transmit(&l, 0) == 0);
    flush_in_flight(&l);
    expect_ack(DVM_RESULT_BUSY, 22);
    assert(dvm_link_transmit(&l, 0) == 0);
    write_error = EAGAIN;
    assert(dvm_link_transmit(&l, POLLOUT) == 0);
    assert(dvm_link_poll(&l, &uart, &shell, 51) == 51 && shell.fd < 0);
    /* Even stale readiness can't read the next bytes into the borrowed buffer. */
    assert(dvm_link_receive(&l, 0, POLLIN | POLLHUP, cmd) == 0);
    write_error = 0;
    flush_in_flight(&l);
    expect_frame(output, sizeof(output));

    assert(dvm_link_poll(&l, &uart, &shell, 51) == 51 && shell.fd >= 0);
    assert(poll(&shell, 1, 250) == 1 && (shell.revents & POLLIN));
    assert(dvm_link_receive(&l, 0, shell.revents, cmd) == 0);
    assert(dvm_link_transmit(&l, 0) == 0);
    flush_in_flight(&l);
    memcpy(output + 1, tail, sizeof(tail));
    expect_frame(output, 1 + sizeof(tail));

    queue_commands(DVM_CMD_SHELL_OPEN, 23, 0, 0);
    assert(dvm_link_poll(&l, &uart, &shell, 51) == 51);
    struct pollfd fds[] = { uart, shell };
    /* The UART and old pipe are simultaneously ready. */
    assert(poll(&fds[0], 1, 250) == 1 && (fds[0].revents & POLLIN));
    assert(poll(fds, 2, 250) == 2 && (fds[1].revents & POLLHUP));
    l.gap = false;
    assert(dvm_link_receive(&l, fds[0].revents, fds[1].revents, cmd) == 0);
    assert(uart_reads == 0 && l.gap && dvm_link_enabled(&l));
    assert(dvm_link_poll(&l, &uart, &shell, 51) == 0 && !uart.events && shell.fd < 0);
    /* DATA can be prepared after EOF, but CLOSED wins and freezes UART RX. */
    dvm_link_data(&l, &span, 2, false);
    assert(dvm_link_transmit(&l, 0) == 0);
    assert(dvm_link_poll(&l, &uart, &shell, 51) == 51 && uart.events == POLLOUT);
    assert(dvm_link_receive(&l, POLLIN, 0, cmd) == 0 && uart_reads == 0);
    flush_in_flight(&l);
    const uint8_t closed = DVM_TYPE_EVENT | DVM_EVENT_SHELL_CLOSED;
    expect_frame(&closed, sizeof(closed));
    assert(dvm_link_borrowed(&l) && l.gap);
    assert(dvm_link_receive(&l, POLLIN, 0, cmd) == 2 && cmd[1] == 23);
    assert(dvm_link_shell(&l, cmd, 2) == 0);
    assert(!dvm_link_borrowed(&l) && l.gap);
    assert(dvm_link_transmit(&l, 0) == 0);
    flush_in_flight(&l);
    expect_ack(DVM_RESULT_OK, 23);
    assert(dvm_link_poll(&l, &uart, &shell, 51) == 51 && shell.fd >= 0);
    teardown(&l);
}

static void test_shell_close_and_replay(void)
{
    struct dvm_link l;
    struct pollfd uart, shell;
    uint8_t cmd[DVM_COMMAND_MAX];
    setup(&l);
    open_shell(&l, 30);
    const uint8_t input[] = { DVM_TYPE_COMMAND | DVM_CMD_SHELL_INPUT, 31, 'h', 'i' };
    force_full = true;
    assert(dvm_link_shell(&l, input, sizeof(input)) == -EAGAIN);
    assert(dvm_link_transmit(&l, 0) == 0);
    flush_in_flight(&l);
    expect_ack(DVM_RESULT_BUSY, 31);
    assert(read(child_in, cmd, sizeof(cmd)) < 0 && errno == EAGAIN);
    force_full = false;
    for (unsigned int i = 0; i < 2; i++) {
        assert(dvm_link_shell(&l, input, sizeof(input)) == 0);
        assert(dvm_link_transmit(&l, 0) == 0);
        flush_in_flight(&l);
        expect_ack(DVM_RESULT_OK, 31);
    }
    assert(read(child_in, cmd, sizeof(cmd)) == 2 && !memcmp(cmd, input + 2, 2));
    assert(read(child_in, cmd, sizeof(cmd)) < 0 && errno == EAGAIN);

    const uint8_t output[] = { DVM_TYPE_EVENT | DVM_EVENT_SHELL_DATA, 'a', HDLC_ESCAPE };
    assert(write(child_out, output + 1, sizeof(output) - 1) == (ssize_t)sizeof(output) - 1);
    queue_commands(DVM_CMD_SHELL_CLOSE, 32, 0, 0);
    assert(dvm_link_poll(&l, &uart, &shell, 51) == 51);
    struct pollfd fds[] = { uart, shell };
    assert(poll(&fds[0], 1, 250) == 1 && (fds[0].revents & POLLIN));
    assert(poll(fds, 2, 250) == 2 && (fds[1].revents & POLLIN));
    assert(dvm_link_receive(&l, fds[0].revents, fds[1].revents, cmd) == 2 && cmd[1] == 32);
    assert(dvm_link_shell(&l, cmd, 2) == 0 && l.gap && dvm_link_enabled(&l));
    assert(dvm_link_transmit(&l, 0) == 0);
    flush_in_flight(&l);
    expect_ack(DVM_RESULT_OK, 32);
    assert(dvm_link_poll(&l, &uart, &shell, 51) == 51 && shell.fd < 0);
    child_exit();

    open_shell(&l, 33);
    assert(write(child_out, output + 1, sizeof(output) - 1) == (ssize_t)sizeof(output) - 1);
    assert(dvm_link_poll(&l, &uart, &shell, 51) == 51);
    assert(poll(&shell, 1, 250) == 1 && (shell.revents & POLLIN));
    assert(dvm_link_receive(&l, 0, shell.revents, cmd) == 0);
    assert(dvm_link_transmit(&l, 0) == 0);
    write_limit = 1;
    assert(dvm_link_transmit(&l, POLLOUT) == 0 && !dvm_link_idle(&l));
    assert(shell_command(&l, DVM_CMD_SHELL_CLOSE, 34) == 0 && !dvm_link_idle(&l));
    flush_in_flight(&l);
    expect_frame(output, sizeof(output));
    assert(dvm_link_transmit(&l, 0) == 0);
    flush_in_flight(&l);
    expect_ack(DVM_RESULT_OK, 34);
    assert(dvm_link_poll(&l, &uart, &shell, 51) == 51 && shell.fd < 0);
    teardown(&l);
}

static void test_cleanup(void)
{
    struct dvm_link l = { 0 };
    const unsigned int closed = close_calls;
    dvm_link_close(&l);
    dvm_link_close(&l);
    assert(close_calls == closed); /* No endpoint close, including fd 0. */
    master = posix_openpt(O_RDWR | O_NOCTTY);
    assert(master >= 0);
    fail_open = true;
    assert(dvm_link_open(&l) == -ENOENT);
    dvm_link_close(&l);
    dvm_link_close(&l);
    assert(close_calls == closed);
    assert(fcntl(master, F_GETFD) >= 0);
    assert(close(master) == 0);
    master = -1;
    fail_open = false;
}

int main(void)
{
    test_cleanup();
    test_rx_gating();
    test_data_loan();
    test_shell_eof();
    test_shell_close_and_replay();
    puts("link: 5 scenario groups passed");
    return 0;
}
