#include "frontend.h"
/* Drive the real dvm_run, including initialization and cleanup. Events model
 * module boundaries, never a second implementation of the production loop.
 * Real link, acquisition, config, measurement and rate code are linked.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include "rate.h"

#include "../src/device/dvm.c"

#define UART_FD 10
#define ADC_FD 11
#define SHELL_FD 12
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define MID 0x800000
#define BAD (1u << 30)

struct frame {
    uint8_t head[DVM_RESPONSE_MAX];
    uint8_t bytes[DVM_BATCH_RECORDS * DVM_RECORD_SIZE];
    size_t head_len, len;
    const void* loan;
    bool completed;
};
struct event {
    short uart, adc, shell;
    struct request command;
    bool buffered, hold, cal_done, cal_tail, local, local_query;
    int poll_error, adc_error, rx_error, tx_error, send_error;
    int start_error, stop_error, config_error;
    int count, shell_bytes;
    uint8_t channel;
    int32_t code;
    clock_t time;
    /* Assertions after this iteration, evaluated at the next poll. */
    int state, frames, reads, rx, starts, stops, configs, finishes, aborts;
    int shell_reads, shell_opens, local_queries, timeout, gap;
    bool borrowed, no_io;
};
static struct {
    struct event events[96];
    size_t used, next;
    struct event* e;
    struct request pending;
    struct frame frames[64];
    unsigned sends, reads, rx, starts, stops, configs, finishes, aborts;
    unsigned shell_reads, shell_opens, shell_closes, shell_inputs, local_queries, cal_starts;
    unsigned consumes, samples, bad_samples, queries, initialized, deinitialized;
    unsigned transport_opened, transport_closed, online, offline, selects, fifo_resets;
    uint32_t selected_rate;
    dvm_adc_early_cb_t early;
    int mux_path, mux_source;
    unsigned no_io_reads, no_io_rx, no_io_shell, no_io_advance, advances;
    bool tx, live, opened, pending_buffered, local_pending, local_query_pending;
    int init_error, open_error, start_error, config_error, cal_error, load_error;
    int finish_status, terminal_error;
    clock_t now, cal_deadline;
    unsigned deadline_polls;
    bool timed_cal;
    const char* name;
} io;
static struct dvm_adc_s {
    int unused;
} adc;

static void intact(void)
{
    if (io.tx) {
        const struct frame* f = &io.frames[io.sends - 1];
        assert(!f->len || !memcmp(f->loan, f->bytes, f->len));
    }
}

static void check_event(void)
{
    if (!io.e)
        return;
    const struct event* e = io.e;
    assert(!(g_dvm.config.flags & DVM_CONFIG_RUN));
#define CHECK(field, value)                                                                                                      \
    do {                                                                                                                         \
        if (e->field >= 0 && (unsigned)e->field != (unsigned)(value)) {                                                          \
            fprintf(stderr, "%s event %zu: %s expected %d got %u\n", io.name, io.next - 1, #field, e->field, (unsigned)(value)); \
            abort();                                                                                                             \
        }                                                                                                                        \
    } while (0)
    CHECK(state, g_dvm.state);
    CHECK(frames, io.sends);
    CHECK(reads, io.reads);
    CHECK(rx, io.rx);
    CHECK(starts, io.starts);
    CHECK(stops, io.stops);
    CHECK(configs, io.configs);
    CHECK(finishes, io.finishes);
    CHECK(aborts, io.aborts);
    CHECK(shell_reads, io.shell_reads);
    CHECK(shell_opens, io.shell_opens);
    CHECK(local_queries, io.local_queries);
    CHECK(gap, g_dvm.link.gap);
#undef CHECK
    switch (g_dvm.state) {
    case IDLE:
        assert(g_dvm.acquisition.state == DVM_ACQ_STOPPED);
        break;
    case MEASURING:
        assert(g_dvm.acquisition.state == DVM_ACQ_SAMPLING);
        break;
    case STOPPING:
        assert(g_dvm.acquisition.state == DVM_ACQ_DRAINING);
        break;
    case CALIBRATING:
        assert(g_dvm.acquisition.state == (g_dvm.calibration.progress == DVM_CAL_NEXT_STEP ? DVM_ACQ_DRAINING : DVM_ACQ_SAMPLING));
        break;
    }
    if (e->borrowed) {
        assert(dvm_link_borrowed(&g_dvm.link) && io.tx);
        const struct frame* f = &io.frames[io.sends - 1];
        assert((f->head[0] & DVM_TYPE_MASK) == DVM_TYPE_DATA);
        assert(f->loan == g_dvm.link.data.records);
    }
    if (e->no_io) {
        assert(io.reads == io.no_io_reads && io.rx == io.no_io_rx);
        assert(io.shell_reads == io.no_io_shell && io.advances == io.no_io_advance);
    }
    intact();
}

int __real_dvm_link_poll(struct dvm_link*, struct pollfd*, struct pollfd*, int);
int __wrap_dvm_link_poll(struct dvm_link* l, struct pollfd* uart, struct pollfd* shell, int timeout)
{
    /* Simulate bytes already in the transport's software buffer. Poll and
     * receive must see the same bytes until transport_receive consumes them. */
    assert(l == &g_dvm.link);
    io.pending_buffered |= io.next < io.used && io.events[io.next].buffered;
    return __real_dvm_link_poll(l, uart, shell, timeout);
}

int __wrap_poll(struct pollfd* fds, nfds_t count, int timeout)
{
    assert(count == IO_COUNT && io.online && io.live && io.opened);
    assert(fds[IO_UART].fd == UART_FD);
    assert(fds[IO_ADC].fd == (g_dvm.acquisition.state == DVM_ACQ_SAMPLING ? ADC_FD : -1));
    assert(fds[IO_SHELL].fd == dvm_shell_pollfd(&g_dvm.link.shell));
    check_event();
    if (io.next == io.used) {
        io.e = NULL;
        errno = io.terminal_error;
        return -1;
    }
    io.e = &io.events[io.next++];
    struct event* e = io.e;
    if (g_dvm.state == CALIBRATING && io.timed_cal) {
        assert(timeout == 17);
        io.deadline_polls++;
    }
    if (e->timeout >= 0 && !(e->timeout == 0 ? timeout == 0 : timeout > 0)) {
        fprintf(stderr, "%s event %zu timeout expected %d got %d\n", io.name, io.next - 1, e->timeout, timeout);
        abort();
    }
    if (e->command.len) {
        assert(!io.pending.len);
        io.pending = e->command;
    }
    io.now += e->time;
    io.local_pending |= e->local;
    io.local_query_pending |= e->local_query;
    io.no_io_reads = io.reads;
    io.no_io_rx = io.rx;
    io.no_io_shell = io.shell_reads;
    io.no_io_advance = io.advances;
    const short ready[] = { e->uart, e->adc, e->shell };
    int n = 0;
    for (unsigned i = 0; i < IO_COUNT; i++) {
        fds[i].revents = fds[i].fd < 0 ? 0 : ready[i] & (fds[i].events | POLLERR | POLLHUP | POLLNVAL);
        n += fds[i].revents != 0;
    }
    if (e->poll_error) {
        for (unsigned i = 0; i < IO_COUNT; i++)
            fds[i].revents = POLLIN | POLLOUT | POLLERR;
        errno = e->poll_error;
        return -1;
    }
    return n;
}

clock_t clock_systime_ticks(void) { return io.now; }
int __wrap_usleep(useconds_t usec)
{
    (void)usec;
    return 0;
}
bool __real_dvm_acquisition_next(struct dvm_acquisition*, struct dvm_acquisition_span*);
void __real_dvm_acquisition_reset(struct dvm_acquisition*, uint8_t);
bool __wrap_dvm_acquisition_next(struct dvm_acquisition* m, struct dvm_acquisition_span* span)
{
    assert(m == &g_dvm.acquisition && m->adc == &adc);
    assert(!dvm_link_borrowed(&g_dvm.link));
    assert(!io.tx || (io.frames[io.sends - 1].head[0] & DVM_TYPE_MASK) != DVM_TYPE_DATA);
    intact();
    return __real_dvm_acquisition_next(m, span);
}
void __wrap_dvm_acquisition_reset(struct dvm_acquisition* m, uint8_t mask)
{
    assert(m == &g_dvm.acquisition && m->adc == &adc);
    assert(!dvm_link_borrowed(&g_dvm.link));
    intact();
    __real_dvm_acquisition_reset(m, mask);
}

int dvm_adc_initialize(dvm_adc_t** out)
{
    assert(out == &g_dvm.acquisition.adc && g_dvm.state == IDLE && !io.live);
    io.initialized++;
    if (io.init_error)
        return io.init_error;
    io.live = true;
    *out = &adc;
    return 0;
}
void dvm_adc_deinitialize(dvm_adc_t* dev)
{
    assert(dev == g_dvm.acquisition.adc && dev == &adc && io.live && !io.opened && io.stops);
    assert(io.transport_closed == io.transport_opened && !dvm_link_borrowed(&g_dvm.link));
    io.live = false;
    io.deinitialized++;
}
int dvm_adc_fd(const dvm_adc_t* dev)
{
    assert(dev == &adc);
    return ADC_FD;
}
ssize_t dvm_adc_read(dvm_adc_t* dev, void* buf, size_t size)
{
    assert(dev == &adc && io.live && io.e);
    assert(g_dvm.acquisition.state != DVM_ACQ_STOPPED);
    io.reads++;
    struct event* e = io.e;
    if (!e->count)
        return e->adc_error;
    unsigned n = size / sizeof(struct adc_msg_s);
    if (n > (unsigned)e->count)
        n = e->count;
    struct adc_msg_s* p = buf;
    for (unsigned i = 0; i < n; i++)
        p[i] = (struct adc_msg_s) { e->channel, e->code };
    e->count -= n;
    intact();
    return n * sizeof(*p);
}
int dvm_adc_start(dvm_adc_t* dev, dvm_adc_early_cb_t cb)
{
    assert(dev == &adc && io.live);
    assert(!dvm_link_borrowed(&g_dvm.link));
    io.early = cb;
    io.starts++;
    if (io.starts == 1) {
        assert(cb && g_dvm.config.count == 3 && g_dvm.config.switched);
        assert(g_dvm.config.scan[0] == DVM_CH0 && g_dvm.config.scan[1] == DVM_AZ0
            && g_dvm.config.scan[2] == DVM_PC0);
    }
    if (io.e && io.e->start_error) {
        int ret = io.e->start_error;
        io.e->start_error = 0; /* One failed start, then the rollback may restart. */
        return ret;
    }
    return io.start_error;
}
int dvm_adc_stop(dvm_adc_t* dev)
{
    assert(dev == &adc && io.live);
    io.stops++;
    return io.e ? io.e->stop_error : 0;
}
int dvm_adc_reset_fifo(dvm_adc_t* dev)
{
    assert(dev == &adc && io.live && !dvm_link_borrowed(&g_dvm.link));
    io.fifo_resets++;
    return 0;
}
int dvm_adc_set_delay(dvm_adc_t* dev, bool delay)
{
    (void)delay;
    assert(dev == &adc && io.live && !dvm_link_borrowed(&g_dvm.link));
    intact();
    io.configs++;
    return io.e ? io.e->config_error : io.config_error;
}
void dvm_adc_chan_enable(dvm_adc_t* dev, uint8_t slot, bool enable)
{
    assert(dev == &adc && slot < 8);
    (void)enable;
}
void dvm_adc_slot_configure(dvm_adc_t* dev, uint8_t slot, uint8_t path)
{
    assert(dev == &adc && slot < 8 && path < 2);
}
float dvm_adc_set_sample_rate(dvm_adc_t* dev, uint8_t slot, float request)
{
    assert(dev == &adc && slot < 8 && request > 0);
    float actual;
    dvm_rate_resolve(request, &actual);
    return actual;
}
int dvm_adc_flush_config(dvm_adc_t* dev)
{
    assert(dev == &adc);
    return 0;
}
int dvm_dac_set_value(uint8_t value)
{
    (void)value;
    return 0;
}
void daq1000_gain_set(daq1000_chan_t ch, daq1000_gain_t gain)
{
    (void)ch;
    (void)gain;
}
void daq1000_mux_set(daq1000_chan_t ch, daq1000_mux_t mux)
{
    io.mux_path = ch;
    io.mux_source = mux;
}

int dvm_transport_open(struct dvm_transport* t)
{
    assert(t == &g_dvm.link.transport && io.live && !io.opened);
    io.transport_opened++;
    if (io.open_error)
        return io.open_error;
    t->fd = UART_FD;
    io.opened = true;
    return 0;
}
void dvm_transport_close(struct dvm_transport* t)
{
    assert(t == &g_dvm.link.transport && io.live && io.transport_opened && !io.transport_closed);
    intact();
    io.transport_closed++;
    io.opened = io.tx = false;
    t->fd = -1;
}
int dvm_transport_fd(const struct dvm_transport* t)
{
    assert(t == &g_dvm.link.transport && io.opened);
    return t->fd;
}
bool dvm_transport_rx_buffered(const struct dvm_transport* t)
{
    assert(t == &g_dvm.link.transport);
    return io.pending_buffered;
}
int dvm_transport_receive(struct dvm_transport* t, uint8_t out[DVM_COMMAND_MAX])
{
    assert(t == &g_dvm.link.transport && io.opened && io.e);
    io.rx++;
    if (io.e->rx_error)
        return io.e->rx_error;
    int n = io.pending.len;
    memcpy(out, io.pending.body, n);
    io.pending.len = 0;
    io.pending_buffered = false;
    return n;
}
bool dvm_transport_tx_busy(const struct dvm_transport* t)
{
    assert(t == &g_dvm.link.transport);
    return io.tx;
}
int dvm_transport_send(struct dvm_transport* t, const void* head, size_t hlen, const void* data, size_t len)
{
    assert(t == &g_dvm.link.transport && io.opened && !io.tx && io.sends < COUNT(io.frames));
    const uint8_t* header = head;
    if ((header[0] & DVM_TYPE_MASK) == DVM_TYPE_DATA) {
        assert(!!(header[0] & DVM_DATA_GAP) == g_dvm.link.gap);
        assert(dvm_link_borrowed(&g_dvm.link) && data == g_dvm.link.data.records);
    }
    if (io.e->send_error)
        return io.e->send_error;
    struct frame* f = &io.frames[io.sends++];
    assert(hlen <= sizeof(f->head) && len <= sizeof(f->bytes));
    memcpy(f->head, head, hlen);
    if (len)
        memcpy(f->bytes, data, len);
    f->head_len = hlen;
    f->len = len;
    f->loan = data;
    io.tx = true;
    return 0;
}
int dvm_transport_advance(struct dvm_transport* t)
{
    assert(t == &g_dvm.link.transport && io.opened && io.tx && io.e && (io.e->uart & POLLOUT));
    intact();
    io.advances++;
    if (io.e->tx_error)
        return io.e->tx_error;
    if (!io.e->hold) {
        io.tx = false;
        io.frames[io.sends - 1].completed = true;
    }
    return 0;
}

/* Fake the module contract, including its event loan. Real pipe behavior has
 * a separate Shell module test; this test covers its use by dvm_run. */
bool dvm_shell_active(const struct dvm_shell* s) { return s->pid > 0 && s->output >= 0; }
bool dvm_shell_pending(const struct dvm_shell* s) { return s->len != 0; }
bool dvm_shell_closing(const struct dvm_shell* s) { return s->len == UINT8_MAX; }
int dvm_shell_pollfd(const struct dvm_shell* s) { return dvm_shell_active(s) && !s->len ? SHELL_FD : -1; }
void dvm_shell_close(struct dvm_shell* s)
{
    if (dvm_shell_active(s)) {
        io.shell_closes++;
        s->output = -1;
        s->gap = true;
        if (!s->in_flight)
            s->len = 0;
    }
}
int dvm_shell_command(struct dvm_shell* s, const uint8_t* body, uint8_t len)
{
    if ((body[0] & DVM_CODE_MASK) == DVM_CMD_SHELL_INPUT) {
        assert(len > 2 && len <= 2 + DVM_SHELL_INPUT_MAX);
        if (!dvm_shell_active(s))
            return -EPIPE;
        io.shell_inputs++;
        return 0;
    }
    assert(len == 2);
    if ((body[0] & DVM_CODE_MASK) == DVM_CMD_SHELL_OPEN) {
        if (dvm_shell_active(s))
            return -EBUSY;
        assert(!s->in_flight && !dvm_shell_closing(s));
        s->pid = 1;
        s->output = SHELL_FD;
        io.shell_opens++;
    } else {
        assert((body[0] & DVM_CODE_MASK) == DVM_CMD_SHELL_CLOSE);
        dvm_shell_close(s);
    }
    return 0;
}
int dvm_shell_receive(struct dvm_shell* s)
{
    assert(dvm_shell_pollfd(s) == SHELL_FD && !s->in_flight && io.e);
    intact();
    io.shell_reads++;
    int n = io.e->shell_bytes;
    if (n > 0) {
        assert((unsigned)n <= DVM_SHELL_DATA_MAX);
        memset(s->data, 0x5a, n);
        s->len = n;
    } else if (n != -EAGAIN && n != -EINTR) {
        dvm_shell_close(s);
        s->len = UINT8_MAX;
    }
    return n > 0 ? n : 0;
}
bool dvm_shell_output(const struct dvm_shell* s, uint8_t* h, const void** p, size_t* n)
{
    if (!s->len)
        return false;
    *h = DVM_TYPE_EVENT | (s->len == UINT8_MAX ? DVM_EVENT_SHELL_CLOSED : DVM_EVENT_SHELL_DATA);
    *p = s->len == UINT8_MAX ? NULL : s->data;
    *n = s->len == UINT8_MAX ? 0 : s->len;
    return true;
}
void dvm_shell_tx(struct dvm_shell* s, bool busy)
{
    s->in_flight = busy;
    if (!busy)
        s->len = 0;
}
bool dvm_shell_take_gap(struct dvm_shell* s)
{
    bool gap = s->gap;
    s->gap = false;
    return gap;
}

int dvm_cal_load(struct dvm_calibration* cal)
{
    assert(cal == &g_dvm.calibration);
    return io.load_error;
}
void dvm_cal_select(struct dvm_calibration* cal, uint32_t rate)
{
    assert(cal == &g_dvm.calibration && rate);
    io.selects++;
    io.selected_rate = rate;
}
void dvm_cal_local_online(bool online)
{
    if (online)
        io.online++;
    else {
        io.offline++;
        io.online = 0;
    }
}
int dvm_cal_submit(struct dvm_calibration* cal, uint8_t op, const uint8_t* args,
    uint8_t len, uint8_t* body, uint8_t* size)
{
    *size = 0;
    (void)body;
    assert(!cal->request.op);
    if (op == DVM_CMD_GET_CALIBRATION || op == DVM_CMD_GET_CAL_POINT
        || op == DVM_CMD_GET_SELF_CAL || op == DVM_CMD_GET_SELF_RATES) {
        io.queries++;
        return 0;
    }
    assert(op == DVM_CMD_CALIBRATE && len == 5 && args[0] == 0);
    cal->request.op = op;
    cal->local = false;
    return 1;
}
int dvm_cal_take_local(struct dvm_calibration* cal)
{
    if (cal->request.op)
        return 0;
    if (io.local_query_pending) {
        io.local_query_pending = false;
        io.local_queries++;
        return 0; /* Queries reply immediately without reserving a mutation. */
    }
    if (!io.local_pending)
        return 0;
    io.local_pending = false;
    cal->local = true;
    cal->request.op = DVM_CMD_CALIBRATE;
    return 1;
}
int dvm_cal_step(struct dvm_calibration* cal, struct dvm_acquisition* m, struct dvm_config* cfg)
{
    assert(m == &g_dvm.acquisition && m->adc == &adc && !(cfg->flags & DVM_CONFIG_RUN));
    assert(g_dvm.state == CALIBRATING && !g_dvm.link.data.records);
    if (!cal->running) {
        assert(m->state == DVM_ACQ_STOPPED && !io.tx);
        io.cal_starts++;
        io.cal_deadline = io.now + 17;
        cal->running = true;
        cal->progress = DVM_CAL_COLLECTING;
        assert(dvm_acquisition_start(m, dvm_scan_mask(cfg), NULL) == 0);
    }
    if (io.e->cal_done || (io.timed_cal && io.now >= io.cal_deadline)
        || (cal->progress == DVM_CAL_NEXT_STEP && dvm_acquisition_drained(m))) {
        if (m->state == DVM_ACQ_SAMPLING)
            assert(dvm_acquisition_stop(m) == 0);
        assert(dvm_acquisition_configure(m, cfg, NULL) == 0);
        cal->running = false;
        return 1;
    }
    return 0;
}
int dvm_cal_consume(struct dvm_calibration* cal, struct dvm_acquisition* m, const struct dvm_acquisition_span* span)
{
    assert(cal->running && m == &g_dvm.acquisition && m->adc == &adc && g_dvm.state == CALIBRATING);
    io.consumes++;
    io.samples += span->count;
    io.bad_samples += span->invalid;
    if (io.e->cal_tail) {
        assert(dvm_acquisition_stop(m) == 0);
        cal->progress = DVM_CAL_NEXT_STEP;
    }
    return 0;
}
int dvm_cal_abort(struct dvm_calibration* cal, struct dvm_acquisition* m, struct dvm_config* cfg, int error)
{
    assert(cal->running && m == &g_dvm.acquisition && m->adc == &adc && error < 0);
    io.aborts++;
    if (io.cal_error)
        return io.cal_error;
    assert(dvm_acquisition_stop(m) == 0);
    assert(dvm_acquisition_configure(m, cfg, NULL) == 0);
    io.finish_status = DVM_RESULT_FAILED;
    cal->running = false;
    return 1;
}
int dvm_cal_finish(struct dvm_calibration* cal, uint8_t* body, uint8_t* size, bool* local, bool* replay)
{
    assert(cal->request.op && !cal->running);
    io.finishes++;
    *local = cal->local;
    *replay = io.finish_status == DVM_RESULT_OK;
    *size = cal->local ? 0 : 1;
    body[0] = io.finish_status;
    cal->request.op = 0;
    return io.finish_status;
}
int dvm_cal_timeout(const struct dvm_calibration* cal, int max_ms)
{
    if (!cal->running || cal->progress == DVM_CAL_NEXT_STEP)
        return max_ms;
    return max_ms >= 0 && max_ms < 17 ? max_ms : 17;
}
uint32_t dvm_cal_correct(const struct dvm_calibration* cal, const struct dvm_config* cfg, uint8_t ch, uint32_t code)
{
    (void)cal;
    (void)cfg;
    (void)ch;
    (void)code;
    abort();
}
uint32_t dvm_cal_baseline(const struct dvm_calibration* cal, const struct dvm_config* cfg, uint8_t ch)
{
    (void)cal;
    (void)cfg;
    (void)ch;
    abort();
}
int32_t dvm_cal_voltage(const struct dvm_calibration* cal, uint8_t ch, uint8_t gain, uint32_t code, struct dvm_voltage_segment* seg)
{
    (void)cal;
    (void)ch;
    (void)gain;
    (void)code;
    (void)seg;
    abort();
}

static struct event* event(short uart, short adc_events, short shell)
{
    assert(io.used < COUNT(io.events));
    struct event* e = &io.events[io.used++];
    *e = (struct event) { .uart = uart, .adc = adc_events, .shell = shell, .code = MID, .adc_error = -EAGAIN, .shell_bytes = -EAGAIN, .state = -1, .frames = -1, .reads = -1, .rx = -1, .starts = -1, .stops = -1, .configs = -1, .finishes = -1, .aborts = -1, .shell_reads = -1, .shell_opens = -1, .local_queries = -1, .timeout = -1, .gap = -1 };
    return e;
}
static struct event* cmd(uint8_t op, uint8_t id)
{
    struct event* e = event(POLLIN, 0, 0);
    e->command = (struct request) { { DVM_TYPE_COMMAND | op, id }, 2 };
    if (op == DVM_CMD_CALIBRATE) {
        e->command.len = 7;
        dvm_put_le32(e->command.body + 3, 1000000);
    }
    return e;
}
static struct event* set(uint8_t id, uint32_t rate)
{
    struct event* e = cmd(DVM_CMD_SET, id);
    uint8_t* p = e->command.body + 2;
    *p++ = DVM_PARAM_RATE_MHZ;
    dvm_put_le32(p, rate);
    p += 4;
    *p++ = DVM_PARAM_AUTO_ZERO;
    *p++ = 0;
    *p++ = DVM_PARAM_CH0_GAIN;
    *p++ = DVM_WIRE_GAIN_X1;
    *p++ = DVM_PARAM_CH1_GAIN;
    *p++ = DVM_WIRE_GAIN_X1;
    *p++ = DVM_PARAM_CH0_AUTO_GAIN;
    *p++ = 0;
    *p++ = DVM_PARAM_CH1_AUTO_GAIN;
    *p++ = 0;
    *p++ = DVM_PARAM_RAW;
    *p++ = 1;
    e->command.len = p - e->command.body;
    return e;
}
static void ticks(unsigned count)
{
    while (count--)
        event(POLLOUT, 0, 0);
}
static void setup(const char* name)
{
    memset(&io, 0, sizeof(io));
    io.name = name;
    io.terminal_error = ECANCELED;
    event(0, 0, 0)->state = MEASURING; /* startup event */
    ticks(1);
    set(1, 1000000)->configs = 2; /* deterministic RAW, single-slot data */
    ticks(1);
}
static void run(int result)
{
    int ret = dvm_run();
    if (ret != result) {
        fprintf(stderr, "%s returned %d, expected %d\n", io.name, ret, result);
        abort();
    }
    if (result == -ECANCELED)
        assert(io.next == io.used);
    if (!io.init_error) {
        assert(io.initialized == 1 && io.deinitialized == 1 && !io.live);
        assert(!g_dvm.acquisition.adc && g_dvm.acquisition.state == DVM_ACQ_STOPPED);
        assert(io.transport_opened == (io.config_error == 0) && io.transport_closed == io.transport_opened);
        assert(!io.opened && !io.tx && !dvm_link_borrowed(&g_dvm.link));
        assert(!dvm_shell_active(&g_dvm.link.shell));
        if (io.next)
            assert(io.offline == 1);
    } else
        assert(!io.stops && !io.deinitialized && !io.transport_opened && !io.transport_closed);
}
static unsigned replies(uint8_t id, uint8_t status)
{
    unsigned n = 0;
    for (unsigned i = 0; i < io.sends; i++)
        n += io.frames[i].head[0] == (DVM_TYPE_RESPONSE | status) && io.frames[i].head[1] == id;
    return n;
}

static void check_get(uint8_t id, uint8_t status, bool running)
{
    assert(replies(id, status) == 1);
    for (unsigned i = 0; i < io.sends; i++) {
        const struct frame* f = &io.frames[i];
        if (f->head[0] != (DVM_TYPE_RESPONSE | status) || f->head[1] != id)
            continue;
        assert(f->completed && !f->len);
        assert(f->head_len == DVM_RESPONSE_HEADER_SIZE + (status == DVM_RESULT_OK ? DVM_CONFIG_SIZE : 0));
        if (status == DVM_RESULT_OK)
            assert(!!(f->head[DVM_RESPONSE_HEADER_SIZE + 1] & DVM_CONFIG_RUN) == running);
    }
}

static void check_data(unsigned slot, uint16_t sequence, unsigned count, bool gap)
{
    assert(slot < io.sends);
    const struct frame* f = &io.frames[slot];
    assert(f->head_len == DVM_DATA_HEADER_SIZE && f->completed);
    assert(f->head[0] == (DVM_TYPE_DATA | (gap ? DVM_DATA_GAP : 0)));
    assert(dvm_get_le16(f->head + 2) == sequence);
    assert(f->len == count * DVM_RECORD_SIZE);
}

static void stop_idle(uint8_t id)
{
    cmd(DVM_CMD_STOP, id)->state = STOPPING;
    ticks(3);
}

static void uart_and_states(void)
{
    setup("UART replay and acquisition states");
    cmd(DVM_CMD_GET, 2)->state = MEASURING;
    ticks(1);
    set(1, 1000000)->configs = 2; /* committed mutation replay */
    ticks(1);
    set(1, 2000000)->configs = 2; /* reused ID, different body */
    ticks(1);
    stop_idle(3);
    struct event* e = event(0, 0, 0);
    e->state = IDLE;
    e->timeout = 1; /* Acknowledged ADC drain cannot keep poll at zero. */
    e->reads = 1;
    cmd(DVM_CMD_GET, 6)->state = IDLE;
    ticks(1);
    cmd(DVM_CMD_START, 4)->state = MEASURING;
    ticks(1);
    cmd(DVM_CMD_GET, 7)->state = MEASURING;
    ticks(1);
    stop_idle(5);
    run(-ECANCELED);
    assert(replies(1, DVM_RESULT_OK) == 2 && replies(1, DVM_RESULT_INVALID) == 1);
    check_get(2, DVM_RESULT_OK, true);
    check_get(6, DVM_RESULT_OK, false);
    check_get(7, DVM_RESULT_OK, true);
    assert(replies(3, DVM_RESULT_OK) == 1);
    assert(replies(4, DVM_RESULT_OK) == 1 && replies(5, DVM_RESULT_OK) == 1);
    assert(io.starts == 3 && io.stops == 3 && g_dvm.state == IDLE);
}

static void backpressure(void)
{
    setup("backpressure, buffered GET, full-frame loans");
    struct event* e = event(0, POLLIN, 0);
    e->count = DVM_BATCH_RECORDS;
    e->borrowed = true;
    e->frames = 3;
    e = cmd(DVM_CMD_GET, 20);
    e->uart = 0;
    e->buffered = true;
    e->adc = POLLIN;
    e->count = DVM_BATCH_RECORDS;
    e->code = MID + 1;
    e->borrowed = true;
    e->frames = 3;
    e->timeout = 0;
    e = event(POLLOUT, POLLIN, 0);
    e->count = 4;
    e->hold = true;
    e->borrowed = true;
    e->timeout = 1;
    e->reads = 3;
    ticks(6);
    e = event(0, 0, 0);
    e->timeout = 1;
    e->gap = 1; /* Counted drops follow both accepted batches. */
    event(0, POLLIN, 0)->count = DVM_BATCH_RECORDS;
    ticks(1);
    event(0, POLLIN, 0)->count = DVM_BATCH_RECORDS;
    ticks(1);
    run(-ECANCELED);
    assert(io.frames[2].loan != io.frames[4].loan && replies(20, DVM_RESULT_OK) == 1);
    check_data(2, 0, DVM_BATCH_RECORDS, true);
    check_data(4, DVM_BATCH_RECORDS, DVM_BATCH_RECORDS, false);
    check_data(5, 2 * DVM_BATCH_RECORDS + 4, DVM_BATCH_RECORDS, true);
    check_data(6, 3 * DVM_BATCH_RECORDS + 4, DVM_BATCH_RECORDS, false);
}

static void set_during_tx(void)
{
    setup("SET pending and in-flight DATA, no standby");
    struct event* e = cmd(DVM_CMD_GET, 30);
    e->adc = POLLIN;
    e->count = DVM_BATCH_RECORDS;
    e->frames = 3;
    /* GET wins, DATA is prepared but not yet on the wire. */
    e = set(31, 2000000);
    e->configs = 2;
    event(POLLOUT, 0, 0)->configs = 2;
    event(0, 0, 0)->borrowed = true;
    e = set(31, 2000000);
    e->configs = 2; /* in-flight identical request */
    e = cmd(DVM_CMD_GET, 32);
    e->configs = 2;
    e = event(POLLOUT, 0, 0);
    e->hold = true;
    e->configs = 2;
    event(POLLOUT, 0, 0)->configs = 2;
    e = event(0, 0, 0);
    e->configs = 3;
    e->stops = 0;
    e->state = MEASURING;
    ticks(4);
    run(-ECANCELED);
    assert(replies(30, DVM_RESULT_OK) == 1 && replies(31, DVM_RESULT_OK) == 1);
    assert(replies(32, DVM_RESULT_BUSY) == 1 && io.stops == 1);
    assert(g_dvm.config.request_mhz == 2000000 && io.starts == 3);

    setup("SET start failure restores the previous rate, calibration and delivery");
    e = set(33, 2500000);
    e->start_error = -EIO;
    e->state = MEASURING;
    e->configs = 4; /* Attempt, then full restore. */
    e->starts = 4; /* Startup, baseline SET, failed start, rollback start. */
    e->stops = 0;
    e->gap = 1;
    ticks(1);
    cmd(DVM_CMD_GET, 34);
    ticks(1);
    event(0, POLLIN, 0)->count = DVM_BATCH_RECORDS;
    ticks(1);
    run(-ECANCELED);
    assert(replies(33, DVM_RESULT_FAILED) == 1 && g_dvm.last.body[1] == 1);
    assert(g_dvm.config.request_mhz == 1000000 && io.selected_rate == g_dvm.config.rate_mhz);
    assert(io.selects == 4);
    check_get(34, DVM_RESULT_OK, true);
    check_data(4, 0, DVM_BATCH_RECORDS, true);
    assert(io.frames[4].head[1] == io.frames[1].head[DVM_RESPONSE_HEADER_SIZE]);

    setup("SET rollback failure closes both endpoints without an ACK");
    set(35, 2000000)->config_error = -EIO;
    run(-EIO);
    assert(io.configs == 4 && io.starts == 2 && io.sends == 2);
}

static void calibration_tail(void)
{
    setup("CAL pre-tail and invalid stage tail");
    cmd(DVM_CMD_CALIBRATE, 40)->state = STOPPING;
    struct event* e = cmd(DVM_CMD_GET, 42);
    e->count = 3;
    e->state = STOPPING;
    e = event(0, 0, 0);
    e->uart = POLLOUT; /* Retire the GET BUSY before sending the tail. */
    e->adc_error = -EINTR;
    e->state = STOPPING;
    event(0, 0, 0)->borrowed = true;
    e = event(POLLOUT, 0, 0);
    e->hold = true;
    e->state = STOPPING;
    ticks(2);
    event(0, 0, 0)->state = CALIBRATING;
    cmd(DVM_CMD_CALIBRATE, 40)->frames = 4; /* retry cannot restart calibration */
    cmd(DVM_CMD_GET, 41)->state = CALIBRATING;
    ticks(1);
    e = event(0, POLLIN, 0);
    e->count = DVM_BATCH_RECORDS;
    e->cal_tail = true;
    e = event(0, 0, 0);
    e->count = 1;
    e->channel = 7;
    e->code = BAD;
    ticks(4);
    cmd(DVM_CMD_GET, 43)->state = IDLE;
    ticks(1);
    cmd(DVM_CMD_CALIBRATE, 40);
    ticks(1); /* completed CAL replay, no second start */
    run(-ECANCELED);
    assert(io.cal_starts == 1 && io.finishes == 1 && io.bad_samples == 1);
    assert(io.samples == DVM_BATCH_RECORDS + 1);
    check_data(3, 0, 3, true);
    check_get(42, DVM_RESULT_BUSY, false);
    check_get(41, DVM_RESULT_BUSY, false);
    check_get(43, DVM_RESULT_OK, false);
    assert(replies(40, DVM_RESULT_OK) == 2);
}

static void calibration_errors(void)
{
    setup("CAL ADC error, deferred UART request");
    cmd(DVM_CMD_CALIBRATE, 50);
    ticks(2);
    struct event* e = cmd(DVM_CMD_GET, 51);
    e->adc = POLLIN;
    e->adc_error = -ENODEV;
    e->finishes = 1;
    e->aborts = 1;
    ticks(1);
    e = event(POLLIN, 0, 0);
    e->state = IDLE;
    ticks(1);
    run(-ECANCELED);
    assert(replies(50, DVM_RESULT_FAILED) == 1 && replies(51, DVM_RESULT_OK) == 1);

    for (unsigned interrupted = 0; interrupted <= 1; interrupted++) {
        setup(interrupted ? "CAL timeout advances on EINTR without I/O" : "CAL timeout wakes without ADC or UART I/O");
        cmd(DVM_CMD_CALIBRATE, 52);
        ticks(2);
        e = event(0, 0, 0);
        e->time = 17;
        e->timeout = 1;
        e->poll_error = interrupted ? EINTR : 0;
        e->no_io = true;
        io.timed_cal = true;
        e->finishes = 1;
        e->state = IDLE;
        io.finish_status = DVM_RESULT_FAILED;
        ticks(1);
        run(-ECANCELED);
        assert(replies(52, DVM_RESULT_FAILED) == 1 && io.reads == 1 && io.cal_starts == 1);
        assert(io.deadline_polls == 2);
    }
}

static void shell_eof_order(int pipe_result)
{
    setup(pipe_result ? "Shell pipe error closes without stopping service" : "Shell EOF event precedes OPEN and holds its body");
    cmd(DVM_CMD_SHELL_OPEN, 60);
    ticks(1);
    struct event* e = event(0, 0, POLLIN);
    e->shell_bytes = DVM_SHELL_DATA_MAX;
    e = event(POLLOUT, 0, POLLHUP);
    e->hold = true;
    e->shell_reads = 1;
    ticks(1);
    e = event(0, 0, POLLIN);
    e->shell_bytes = -EINTR;
    e->shell_reads = 2;
    e->frames = 4;
    e = event(0, 0, POLLIN);
    e->shell_reads = 3; /* EAGAIN must not close the pipe either. */
    e->frames = 4;
    e = cmd(DVM_CMD_SHELL_OPEN, 61);
    e->shell = pipe_result ? POLLERR : POLLHUP;
    e->shell_bytes = pipe_result;
    e->shell_opens = 1;
    e->shell_reads = 4;
    e->frames = 5;
    e = event(POLLIN | POLLOUT, 0, 0);
    e->hold = true;
    e->shell_opens = 1;
    event(POLLIN | POLLOUT, 0, 0)->shell_opens = 1;
    event(POLLIN, 0, POLLHUP)->shell_opens = 2;
    ticks(1);
    run(-ECANCELED);
    assert(io.frames[3].head[0] == (DVM_TYPE_EVENT | DVM_EVENT_SHELL_DATA));
    assert(io.frames[3].completed && io.frames[3].len == DVM_SHELL_DATA_MAX);
    assert(io.frames[4].head[0] == (DVM_TYPE_EVENT | DVM_EVENT_SHELL_CLOSED));
    assert(io.frames[4].head_len == 1 && !io.frames[4].len && io.frames[4].completed);
    assert(replies(61, DVM_RESULT_OK) == 1 && io.shell_reads == 4 && io.shell_closes == 2);
}

static void shell_close_order(void)
{
    setup("CLOSE reads old fd before replacement; queued body is stable");
    cmd(DVM_CMD_SHELL_OPEN, 70);
    ticks(1);
    struct event* e = cmd(DVM_CMD_SHELL_CLOSE, 71);
    e->shell = POLLIN;
    e->shell_bytes = 1;
    e->shell_reads = 1;
    ticks(1);
    e = cmd(DVM_CMD_SHELL_OPEN, 72);
    e->shell = POLLIN | POLLHUP;
    e->shell_reads = 1;
    ticks(1);
    e = event(0, 0, POLLIN);
    e->shell_bytes = 1;
    e = cmd(DVM_CMD_SHELL_CLOSE, 73);
    e->shell = POLLIN;
    e->shell_reads = 2;
    ticks(3);
    run(-ECANCELED);
    assert(replies(71, DVM_RESULT_OK) == 1 && replies(72, DVM_RESULT_OK) == 1);
    assert(replies(73, DVM_RESULT_OK) == 1 && io.frames[5].len == 1 && io.frames[5].completed);
}

static void shell_configuration_fairness(void)
{
    setup("continuous Shell output does not starve SET");
    cmd(DVM_CMD_SHELL_OPEN, 80);
    ticks(1);
    struct event* e = event(0, 0, POLLIN);
    e->shell_bytes = 64;
    e = set(81, 2000000);
    e->shell = POLLIN;
    e->configs = 2;
    e = event(POLLOUT, 0, POLLIN);
    e->hold = true;
    e->configs = 2;
    ticks(1);
    e = event(0, 0, POLLIN);
    e->shell_bytes = 64;
    e->configs = 3;
    ticks(3);
    run(-ECANCELED);
    assert(replies(81, DVM_RESULT_OK) == 1 && io.frames[4].head[1] == 81);
    assert(io.frames[5].head[0] == (DVM_TYPE_EVENT | DVM_EVENT_SHELL_DATA));
}

static void partial_batch(void)
{
    setup("partial DATA deadline and idle non-spinning poll");
    struct event* e = event(0, POLLIN, 0);
    e->count = 2;
    e = event(0, 0, 0);
    e->time = 251;
    e->frames = 2;
    event(0, 0, 0)->timeout = 0;
    ticks(3);
    event(0, 0, 0)->timeout = 1;
    run(-ECANCELED);
    assert(io.frames[2].len == 2 * DVM_RECORD_SIZE && io.reads == 1);
}

static void gap_delivery(void)
{
    setup("GAP survives invalid, pause and TX backpressure");
    struct event* e = event(0, POLLIN, 0);
    e->count = DVM_BATCH_RECORDS; /* Retire the intentional startup SET gap. */
    e->gap = 0;
    ticks(1);

    cmd(DVM_CMD_PAUSE_DATA, 100)->gap = 0;
    ticks(1);
    e = event(0, POLLIN, 0);
    e->count = 1;
    e->code = BAD;
    e = event(0, 0, 0);
    e->time = 20;
    event(0, 0, 0)->gap = 1; /* Invalid never reaches DATA. */
    e = cmd(DVM_CMD_GET, 101);
    e->adc = POLLIN;
    e->count = DVM_BATCH_RECORDS;
    e->gap = 1; /* Neither suppressed valid samples nor GET clears GAP. */
    e->frames = 5;
    event(POLLOUT, 0, 0)->gap = 1;

    cmd(DVM_CMD_START, 102)->gap = 1; /* Resume via FIFO reset. */
    e = event(POLLOUT, POLLIN, 0);
    e->count = DVM_BATCH_RECORDS;
    e->hold = true;
    e->gap = 1; /* DATA is prepared but transport still holds the response. */
    e->frames = 6;
    event(POLLOUT, 0, 0)->gap = 1; /* Response completes, DATA not accepted yet. */
    e = event(0, 0, 0);
    e->gap = 0;
    e->borrowed = true; /* Accepted by transport, not yet completed. */
    e->frames = 7;
    e = event(POLLOUT, 0, 0);
    e->hold = true;
    e->gap = 0;
    e->borrowed = true;
    ticks(1);
    e = event(0, POLLIN, 0);
    e->count = DVM_BATCH_RECORDS;
    e->gap = 0;
    ticks(1);

    /* An overrun after a valid partial tail belongs to the next DATA, not
     * to the preceding tail. The gap-only span itself must not be sent. */
    e = event(0, POLLIN, 0);
    e->count = 2;
    e = event(0, POLLIN, 0);
    e->adc_error = -EIO;
    e->gap = 0;
    ticks(1);
    e = event(0, 0, 0);
    e->gap = 1;
    e->frames = 9;
    e = event(0, POLLIN, 0);
    e->count = DVM_BATCH_RECORDS;
    e->gap = 0;
    ticks(1);
    event(0, POLLIN, 0)->count = DVM_BATCH_RECORDS;
    ticks(1);

    run(-ECANCELED);
    const uint16_t resumed = 2 * DVM_BATCH_RECORDS + 1;
    check_get(101, DVM_RESULT_OK, true); /* PAUSE suspends output, not capture. */
    check_data(2, 0, DVM_BATCH_RECORDS, true);
    check_data(6, resumed, DVM_BATCH_RECORDS, true);
    check_data(7, resumed + DVM_BATCH_RECORDS, DVM_BATCH_RECORDS, false);
    check_data(8, resumed + 2 * DVM_BATCH_RECORDS, 2, false);
    check_data(9, resumed + 2 * DVM_BATCH_RECORDS + 2, DVM_BATCH_RECORDS, true);
    check_data(10, resumed + 3 * DVM_BATCH_RECORDS + 2, DVM_BATCH_RECORDS, false);
    assert(io.sends == 11 && io.fifo_resets == 1);

    setup("failed DATA submission does not acknowledge GAP");
    e = event(0, POLLIN, 0);
    e->count = DVM_BATCH_RECORDS;
    e->send_error = -EPIPE;
    run(-EPIPE);
    assert(io.sends == 2 && g_dvm.link.gap);
}

static void local_and_interrupts(void)
{
    setup("local mutation and repeated EINTR fairness");
    stop_idle(90);
    cmd(DVM_CMD_SHELL_OPEN, 92);
    ticks(1);
    struct event* e = event(0, 0, POLLIN);
    e->shell_bytes = 64;
    for (unsigned i = 0; i < 3; i++) {
        e = event(POLLIN | POLLOUT, POLLIN, POLLIN);
        e->poll_error = EINTR;
        e->local_query = true;
        e->buffered = true;
        e->no_io = true;
        e->local_queries = i + 1;
        e->state = IDLE;
    }
    ticks(1); /* Release the Shell loan after the interrupted iterations. */
    e = event(0, 0, 0);
    e->local = true;
    e->state = CALIBRATING;
    e = event(0, 0, 0);
    e->cal_done = true;
    e->state = IDLE;
    e->finishes = 1;
    ticks(1);
    run(-ECANCELED);
    assert(io.cal_starts == 1 && io.local_queries == 3);
    const struct frame* state_changed = &io.frames[io.sends - 1];
    assert(state_changed->completed && state_changed->head_len == 1 + DVM_CONFIG_SIZE);
    assert(state_changed->head[0] == (DVM_TYPE_EVENT | DVM_EVENT_STATE_CHANGED));
    assert(!(state_changed->head[2] & DVM_CONFIG_RUN));
    assert(!g_dvm.command.len && g_dvm.last.body[1] == 90);

    setup("EINTR never consumes software-ready stopped ADC tail");
    cmd(DVM_CMD_STOP, 91)->state = STOPPING;
    e = event(POLLIN | POLLOUT, POLLIN, POLLIN);
    e->poll_error = EINTR;
    e->no_io = true;
    e->reads = 0;
    e->state = STOPPING;
    ticks(3);
    run(-ECANCELED);
    assert(replies(91, DVM_RESULT_OK) == 1);
}

static void errors_and_cleanup(void)
{
    setup("idle poll and UART hard failure");
    event(0, 0, 0)->timeout = 1;
    event(POLLHUP, POLLIN, 0)->adc_error = -ENODEV;
    run(-EIO);
    assert(!io.reads); /* UART poll error wins before any ADC read. */

    setup("ADC read retry and hard failure");
    struct event* e = event(0, POLLIN, 0);
    e->adc_error = -EINTR;
    e = event(0, POLLIN, 0);
    e->adc_error = -ENODEV;
    run(-ENODEV);
    assert(io.reads == 2);

    setup("UART receive hard failure");
    event(POLLIN, 0, 0)->rx_error = -ENODEV;
    run(-ENODEV);

    setup("TX hard failure releases loan only at close");
    e = event(0, POLLIN, 0);
    e->count = DVM_BATCH_RECORDS;
    event(POLLOUT, 0, 0)->tx_error = -EPIPE;
    run(-EPIPE);
    assert(!io.frames[2].completed && io.transport_closed == 1);

    setup("cal abort fatal error exits without fabricating ACK");
    cmd(DVM_CMD_CALIBRATE, 99);
    ticks(2);
    event(0, POLLNVAL, 0);
    io.cal_error = -EPERM;
    run(-EPERM);
    assert(io.aborts == 1 && !io.finishes && !replies(99, DVM_RESULT_FAILED));

    setup("STOP failure keeps sampling and does not enter drain");
    e = cmd(DVM_CMD_STOP, 98);
    e->stop_error = -EIO;
    e->state = MEASURING;
    ticks(1);
    event(0, POLLIN, 0)->count = DVM_BATCH_RECORDS;
    ticks(1);
    stop_idle(98); /* Failed STOP was not cached. */
    run(-ECANCELED);
    assert(replies(98, DVM_RESULT_FAILED) == 1 && replies(98, DVM_RESULT_OK) == 1);
    check_data(3, 0, DVM_BATCH_RECORDS, true);

    setup("init failure");
    io.init_error = -ENOMEM;
    run(-ENOMEM);
    setup("config failure");
    io.config_error = -EINVAL;
    run(-EINVAL);
    setup("transport open failure");
    io.open_error = -ENODEV;
    run(-ENODEV);
    setup("ADC start failure");
    io.start_error = -EIO;
    run(-EIO);
}

static void startup_storage_failure(void)
{
    setup("storage error does not block default acquisition");
    io.used = 2; /* Startup STATE_CHANGED and its completion, without a SET. */
    io.load_error = -EIO;
    run(-ECANCELED);
    assert(io.selects == 1 && io.configs == 1 && io.starts == 1 && io.stops == 1);
    assert(io.frames[0].head_len == 1 + DVM_CONFIG_SIZE && io.frames[0].completed);
    assert(io.frames[0].head[0] == (DVM_TYPE_EVENT | DVM_EVENT_STATE_CHANGED));
    assert(io.frames[0].head[2] & DVM_CONFIG_RUN);
    assert(g_dvm.config.count == 3 && g_dvm.state == MEASURING);
    assert(io.transport_closed == 1 && io.deinitialized == 1 && io.offline == 1);
}

/* Exercise the real receiver's admission boundaries without advancing any
 * hardware state. Real endpoint argument validation is tested separately.
 */
static void command_admission(void)
{
    const struct request pending = { .body = { DVM_TYPE_COMMAND | DVM_CMD_STOP, 41 }, .len = 2 };
    /* A new client may choose the previous PAUSE_DATA ID for STOP. */
    struct service paused = { .last = { .body = { DVM_TYPE_COMMAND | DVM_CMD_PAUSE_DATA, 41 }, .len = 2 } };
    receive_command(&paused, &pending);
    assert(paused.op == DVM_CMD_STOP && !paused.link.reply_len);

    const uint8_t busy_ops[] = { DVM_CMD_STOP, AUTO_RANGE, CALIBRATION };
    for (unsigned int op = 0; op <= DVM_CODE_MASK; op++) {
        if (op == DVM_CMD_SHELL_OPEN || op == DVM_CMD_SHELL_INPUT || op == DVM_CMD_SHELL_CLOSE)
            continue;
        struct request cmd = { .body = { DVM_TYPE_COMMAND | op, 42 }, .len = 2 };
        bool query = op == DVM_CMD_GET || op == DVM_CMD_GET_CALIBRATION
            || op == DVM_CMD_GET_CAL_POINT || op == DVM_CMD_GET_SELF_CAL
            || op == DVM_CMD_GET_SELF_RATES;
        for (size_t i = 0; i < COUNT(busy_ops); i++) {
            struct service s = { .command = pending, .op = busy_ops[i] };
            receive_command(&s, &cmd);
            assert(s.link.immediate[0] == (DVM_TYPE_RESPONSE | DVM_RESULT_BUSY));
            assert(s.link.immediate[1] == 42 && !s.link.reply_len && s.op == busy_ops[i]);
            assert(!memcmp(&s.command, &pending, sizeof(pending)));
        }

        struct service s = { .last = cmd, .last_reply_len = 2 };
        s.last_reply[0] = DVM_TYPE_RESPONSE | DVM_RESULT_FAILED;
        s.last_reply[1] = 42;
        unsigned int queries = io.queries;
        receive_command(&s, &cmd);
        assert(!s.op && !s.link.immediate[0] && s.link.reply[1] == 42);
        if (query) {
            assert(s.link.reply[0] == (DVM_TYPE_RESPONSE | DVM_RESULT_OK));
            assert(s.link.reply_len == (op == DVM_CMD_GET ? DVM_RESPONSE_MAX : 2));
            assert(io.queries == queries + (op != DVM_CMD_GET));
        } else {
            assert(s.link.reply_len == 2 && !memcmp(s.link.reply, s.last_reply, 2));
            cmd.body[2] = 0x55;
            cmd.len++;
            receive_command(&s, &cmd);
            assert(s.link.reply_len == 2 && s.link.reply[0] == (DVM_TYPE_RESPONSE | DVM_RESULT_INVALID));
        }
    }

    struct service s = { .command = pending, .op = DVM_CMD_STOP };
    receive_command(&s, &pending);
    assert(!s.link.reply_len && !s.link.immediate[0] && s.op == DVM_CMD_STOP);
    s.op = CALIBRATION; /* UART calibration retains the original wire identity. */
    receive_command(&s, &pending);
    assert(!s.link.reply_len && !s.link.immediate[0] && s.op == CALIBRATION);
    s.op = AUTO_RANGE; /* An internal operation is not a UART retransmission. */
    receive_command(&s, &pending);
    assert(s.link.immediate[0] == (DVM_TYPE_RESPONSE | DVM_RESULT_BUSY));

    /* All Shell commands bypass the instrument slot and completed reply cache,
     * even when their ID equals the pending or saved instrument request.
     */
    const uint8_t shell_states[] = { 0, DVM_CMD_STOP, AUTO_RANGE, CALIBRATION };
    struct request instrument = pending;
    instrument.body[1] = 42;
    struct request cmd;
    for (size_t i = 0; i < COUNT(shell_states); i++) {
        s = (struct service) {
            .command = instrument,
            .op = shell_states[i],
            .last = pending,
            .last_reply_len = 2,
            .last_reply = { DVM_TYPE_RESPONSE | DVM_RESULT_FAILED, 41 },
        };
        cmd = (struct request) { .body = { DVM_TYPE_COMMAND | DVM_CMD_SHELL_OPEN, 41 }, .len = 2 };
        receive_command(&s, &cmd);
        assert(s.link.immediate[0] == (DVM_TYPE_RESPONSE | DVM_RESULT_OK));
        assert(s.link.immediate[1] == 41 && dvm_shell_active(&s.link.shell));
        assert(!s.link.reply_len && s.op == shell_states[i]);
        assert(!memcmp(&s.command, &instrument, sizeof(instrument)));
        unsigned int inputs = io.shell_inputs;
        cmd.body[0] = DVM_TYPE_COMMAND | DVM_CMD_SHELL_INPUT;
        cmd.body[1] = 42;
        cmd.body[2] = '\n';
        cmd.len = 3;
        receive_command(&s, &cmd);
        assert(s.link.immediate[0] == (DVM_TYPE_RESPONSE | DVM_RESULT_OK));
        assert(s.link.immediate[1] == 42 && io.shell_inputs == inputs + 1);
        assert(!s.link.reply_len && s.op == shell_states[i]);
        assert(!memcmp(&s.command, &instrument, sizeof(instrument)));
        cmd.body[0] = DVM_TYPE_COMMAND | DVM_CMD_SHELL_CLOSE;
        cmd.body[1] = 43;
        cmd.len = 2;
        receive_command(&s, &cmd);
        assert(s.link.immediate[0] == (DVM_TYPE_RESPONSE | DVM_RESULT_OK));
        assert(s.link.immediate[1] == 43 && !dvm_shell_active(&s.link.shell));
        assert(!s.link.reply_len && s.op == shell_states[i]);
        assert(!memcmp(&s.command, &instrument, sizeof(instrument)));
        assert(!memcmp(&s.last, &pending, sizeof(pending)));
        assert(s.last_reply_len == 2 && s.last_reply[0] == (DVM_TYPE_RESPONSE | DVM_RESULT_FAILED));
    }

    for (uint8_t len = 0; len < DVM_COMMAND_HEADER_SIZE; len++) {
        struct service before = s;
        cmd.len = len;
        receive_command(&s, &cmd);
        assert(!memcmp(&s, &before, sizeof(s)));
    }
    cmd.len = 2;
    cmd.body[0] = DVM_TYPE_EVENT | DVM_CMD_GET;
    struct service before = s;
    receive_command(&s, &cmd);
    assert(!memcmp(&s, &before, sizeof(s)));
}

/* Follow each physical path independently, including last-to-first wrap.
 * Every AZ/precharge expansion is itself one of these logical masks.
 */
static void scan_switching(void)
{
    static const int mux[] = { DAQ1000_MUX_INPUT, DAQ1000_MUX_REF_GND,
        DAQ1000_MUX_PRECHARGE, DAQ1000_MUX_REF, DAQ1000_MUX_DAC, DAQ1000_MUX_REF_GND };
    struct dvm_config* cfg = &g_dvm.config;
    assert(dvm_acquisition_open(&g_dvm.acquisition) == 0);
    *cfg = dvm_default_config();
    assert(dvm_plan_scan(cfg) == 0 && restart_adc(&g_dvm) == 0);
    for (unsigned mask = 1; mask < (1u << DVM_CHANNEL_COUNT); mask++) {
        cfg->channels = mask;
        cfg->flags = 0;
        if (dvm_plan_scan(cfg) < 0)
            continue;
        assert(restart_adc(&g_dvm) == 0);
        assert((io.early != NULL) == cfg->switched);
        if (!io.early)
            continue;
        for (uint8_t slot = 0; slot < cfg->count; slot++) {
            unsigned ch = cfg->scan[slot];
            do {
                ch = (ch + 2) % DVM_CHANNEL_COUNT;
            } while (!(mask & (1u << ch)));
            io.mux_path = -1;
            io.early(slot);
            assert(io.mux_path == (int)(ch & 1) && io.mux_source == mux[ch / 2]);
        }
        io.mux_path = -1;
        io.early(cfg->count);
        assert(io.mux_path == -1);
    }
    assert(dvm_acquisition_close(&g_dvm.acquisition) == 0);
}

int main(void)
{
    scan_switching();
    uart_and_states();
    backpressure();
    set_during_tx();
    calibration_tail();
    calibration_errors();
    shell_eof_order(0);
    shell_eof_order(-EIO);
    shell_close_order();
    shell_configuration_fairness();
    partial_batch();
    local_and_interrupts();
    errors_and_cleanup();
    startup_storage_failure();
    gap_delivery();
    command_admission();
    puts("dvm_run: 13 loop groups + command admission matrix PASS");
    return 0;
}
