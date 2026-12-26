#include "dvm.h"
#include "log.h"

#include <errno.h>
#include <poll.h>
#include <string.h>
#include <unistd.h>

#include "acquisition.h"
#include "cal/calibration.h"
#include "config.h"
#include "dvm_wire.h"
#include "link.h"
#include "measurement.h"

#ifdef CONFIG_NSH_LIBRARY
#define LOCAL_POLL_MS 250
#else
#define LOCAL_POLL_MS (-1)
#endif
#define CALIBRATION 0xfe /* Internal operation; the calibration module owns its request. */
#define AUTO_RANGE 0xff

enum instrument_state { IDLE,
    MEASURING,
    STOPPING, /* Waiting for both the acquisition tail and its DATA frames. */
    CALIBRATING };
enum io_slot { IO_UART,
    IO_ADC,
    IO_SHELL,
    IO_COUNT };

struct request {
    uint8_t body[DVM_COMMAND_MAX];
    uint8_t len;
};

struct service {
    struct dvm_config config;
    struct dvm_config next;
    uint8_t next_source[DVM_SCAN_SLOTS];
    struct dvm_acquisition acquisition;
    struct dvm_measurement measurement;
    struct dvm_calibration calibration;
    struct dvm_link link;
    struct request command;
    struct request last;
    uint8_t last_reply[DVM_RESPONSE_MAX];
    uint8_t generation;
    uint8_t last_reply_len;
    uint8_t op;
    enum instrument_state state;
};

static struct service g_dvm;

static void adc_early_cb(uint8_t slot)
{
    if (slot < g_dvm.config.count)
        dvm_select_source(g_dvm.next_source[slot]);
}

/* Shared delivery reset for START, SET and rollback. No wire or cal policy. */
static int restart_adc(struct service* s)
{
    /* DRDY is gated until start, including during live SET and rollback. */
    if (s->config.switched)
        dvm_plan_switches(&s->config, s->next_source);
    int ret = dvm_acquisition_start(&s->acquisition, dvm_scan_mask(&s->config),
        s->config.switched ? adc_early_cb : NULL);
    if (ret == 0) {
        s->state = MEASURING;
        dvm_measurement_reset(&s->measurement, &s->config);
    }
    return ret;
}

static int start_measurement(struct service* s)
{
    dvm_select_first(&s->config);
    if (s->config.switched)
        usleep(5000);
    return restart_adc(s);
}

static void snapshot(const struct service* s, uint8_t* body)
{
    const struct dvm_config* cfg = &s->config;
    body[0] = s->generation;
    /* RUN is state, not a second copy in the configuration. */
    body[1] = cfg->flags | (s->state == MEASURING ? DVM_CONFIG_RUN : 0);
    body[2] = cfg->gain[0] | (cfg->gain[1] << 2);
    body[3] = cfg->dac;
    dvm_put_le16(body + 4, cfg->channels);
    dvm_put_le32(body + 6, cfg->rate_mhz);
    dvm_put_le32(body + 10, cfg->period_ns);
}

static void reply(struct service* s, uint8_t result, bool with_snapshot)
{
    s->link.reply[0] = DVM_TYPE_RESPONSE | result;
    s->link.reply[1] = s->command.body[1];
    s->link.reply_len = DVM_RESPONSE_HEADER_SIZE;
    if (with_snapshot) {
        snapshot(s, s->link.reply + DVM_RESPONSE_HEADER_SIZE);
        s->link.reply_len += DVM_CONFIG_SIZE;
    }
}

static void state_changed(struct service* s)
{
    s->link.reply[0] = DVM_TYPE_EVENT | DVM_EVENT_STATE_CHANGED;
    snapshot(s, s->link.reply + 1);
    s->link.reply_len = 1 + DVM_CONFIG_SIZE;
}

static bool same_request(const struct request* a, const struct request* b)
{
    return a->len == b->len && !memcmp(a->body, b->body, a->len);
}

/* Only instrument commands use this pending slot. Queries are always fresh.
 * An in-flight retry waits for the first reply. A completed mutation with
 * the same opcode and ID must match byte for byte before replay.
 */
static bool admit_command(struct service* s, const struct request* cmd, uint8_t op)
{
    if (s->op) {
        if (s->op == AUTO_RANGE || !same_request(&s->command, cmd)) {
            s->link.immediate[0] = DVM_TYPE_RESPONSE | DVM_RESULT_BUSY;
            s->link.immediate[1] = cmd->body[1];
        }
        return false;
    }
    s->command = *cmd;
    bool query = op == DVM_CMD_GET || op == DVM_CMD_GET_CALIBRATION
        || op == DVM_CMD_GET_CAL_POINT || op == DVM_CMD_GET_SELF_CAL
        || op == DVM_CMD_GET_SELF_RATES;
    if (query || !s->last.len || memcmp(cmd->body, s->last.body, DVM_COMMAND_HEADER_SIZE))
        return true;
    if (same_request(&s->last, cmd)) {
        memcpy(s->link.reply, s->last_reply, s->last_reply_len);
        s->link.reply_len = s->last_reply_len;
    } else {
        reply(s, DVM_RESULT_INVALID, false);
    }
    return false;
}

static void receive_command(struct service* s, const struct request* cmd)
{
    if (cmd->len < DVM_COMMAND_HEADER_SIZE
        || (cmd->body[0] & DVM_TYPE_MASK) != DVM_TYPE_COMMAND)
        return;
    uint8_t op = cmd->body[0] & DVM_CODE_MASK;
    if (op == DVM_CMD_SHELL_OPEN || op == DVM_CMD_SHELL_INPUT || op == DVM_CMD_SHELL_CLOSE) {
        dvm_link_shell(&s->link, cmd->body, cmd->len);
        return;
    }
    if (!admit_command(s, cmd, op))
        return;

    const uint8_t* args = cmd->body + DVM_COMMAND_HEADER_SIZE;
    uint8_t len = cmd->len - DVM_COMMAND_HEADER_SIZE;
    uint8_t size = 0;
    int ret = -EINVAL;
    switch (op) {
    case DVM_CMD_GET:
        reply(s, len ? DVM_RESULT_INVALID : DVM_RESULT_OK, len == 0);
        return;
    case DVM_CMD_SET:
        if (dvm_parse_config(&s->next, args, len)) {
            s->op = op;
            return;
        }
        break;
    case DVM_CMD_START:
    case DVM_CMD_STOP:
    case DVM_CMD_PAUSE_DATA:
        if (len == 0) {
            s->op = op;
            return;
        }
        break;
    case DVM_CMD_GET_CALIBRATION:
    case DVM_CMD_GET_CAL_POINT:
    case DVM_CMD_GET_SELF_CAL:
    case DVM_CMD_GET_SELF_RATES:
    case DVM_CMD_CALIBRATE:
    case DVM_CMD_SELF_CAL:
    case DVM_CMD_MANAGE_CAL:
    case DVM_CMD_CLEAR_SELF_CAL:
        ret = dvm_cal_submit(&s->calibration, op, args, len,
            s->link.reply + DVM_RESPONSE_HEADER_SIZE, &size);
        if (ret == 1) {
            s->op = CALIBRATION;
            return;
        }
        break;
    default:
        break;
    }
    reply(s, dvm_link_result(ret), false);
    if (ret == 0)
        s->link.reply_len += size;
}

/* Complete one instrument operation; endpoint payloads are already prepared. */
static void complete(struct service* s, int result)
{
    bool replay = result == 0;
    if (s->op == CALIBRATION) {
        uint8_t size = 0;
        bool local;
        uint8_t status = dvm_cal_finish(&s->calibration, s->link.reply + DVM_RESPONSE_HEADER_SIZE,
            &size, &local, &replay);
        s->state = IDLE;
        s->generation++;
        s->link.gap = true;
        if (local) {
            state_changed(s);
            replay = false;
        } else {
            reply(s, status, false);
            s->link.reply_len += size;
        }
    } else if (s->op == AUTO_RANGE) {
        state_changed(s);
        replay = false;
    } else {
        reply(s, result < 0 ? DVM_RESULT_FAILED : DVM_RESULT_OK,
            result == 0 && s->op == DVM_CMD_SET);
    }
    if (replay) {
        s->last = s->command;
        s->last_reply_len = s->link.reply_len;
        memcpy(s->last_reply, s->link.reply, s->link.reply_len);
    }
    s->op = 0;
    dvm_measurement_configured(&s->measurement, &s->config);
}

static int apply_config(struct service* s, int* result)
{
    struct dvm_config previous = s->config;
    bool live = s->state == MEASURING;
    if (live && s->op == DVM_CMD_SET) {
        /* A repeated automatic setting must not force the default wide range. */
        for (int path = 0; path < 2; path++) {
            if (s->next.flags & previous.flags & (DVM_CONFIG_AGC0 << path))
                s->next.gain[path] = previous.gain[path];
        }
    }
    bool same_scan = s->next.channels == previous.channels
        && s->next.count == previous.count
        && memcmp(s->next.scan, previous.scan, previous.count) == 0;
    bool same_frontend = s->next.dac == previous.dac
        && memcmp(s->next.gain, previous.gain, sizeof(previous.gain)) == 0;
    if (same_scan && same_frontend && s->next.request_mhz == previous.request_mhz) {
        uint8_t flags = s->next.flags;
        if (flags != previous.flags) {
            s->config.flags = flags;
            if ((flags ^ previous.flags) & DVM_CONFIG_RAW)
                dvm_measurement_clear_zero(&s->measurement);
            s->generation++;
        }
        *result = 0;
        return 0;
    }

    *result = dvm_acquisition_configure(&s->acquisition, &s->next, &previous);
    if (*result == 0) {
        s->config = s->next;
        if (s->config.rate_mhz != previous.rate_mhz)
            dvm_cal_select(&s->calibration, s->config.rate_mhz);
        if (live)
            *result = restart_adc(s);
    }
    if (*result == 0) {
        s->generation++;
        s->link.gap |= live;
        return 0;
    }

    /* A partial SET must never deliver data. Restore the previous pipeline. */
    bool rate_changed = s->config.rate_mhz != previous.rate_mhz;
    s->config = previous;
    int ret = dvm_acquisition_configure(&s->acquisition, &s->config, NULL);
    if (ret == 0 && rate_changed)
        dvm_cal_select(&s->calibration, s->config.rate_mhz);
    if (ret < 0 || !live)
        return ret;
    s->link.gap = true;
    return restart_adc(s);
}

static int advance_calibration(struct service* s)
{
    int ret = dvm_cal_step(&s->calibration, &s->acquisition, &s->config);
    if (ret > 0)
        complete(s, 0);
    return ret < 0 ? ret : 0;
}

/* State transitions have one owner. Command arrival, ADC progress, TX
 * completion and timeout all reach here; no transition waits in a loop.
 *
 * MEASURING --STOP/CAL--> STOPPING --tail sent--> IDLE
 * IDLE --START--> MEASURING; IDLE --CAL--> CALIBRATING --result--> IDLE
 * SET stays in the same instrument mode and never enters standby here.
 */
static int advance_state(struct service* s)
{
    /* Local commands and automatic range changes use the same pending slot
     * and safe boundaries as UART commands. They are instrument policy, not I/O.
     */
    if (!s->op && !s->link.reply_len) {
#ifdef CONFIG_NSH_LIBRARY
        if (dvm_cal_take_local(&s->calibration)) {
            s->op = CALIBRATION;
            s->command.len = 0; /* Local work has no UART replay identity. */
        }
#endif
        if (!s->op && s->state == MEASURING
            && memcmp(s->measurement.next_gain, s->config.gain, sizeof(s->config.gain))) {
            s->next = s->config;
            memcpy(s->next.gain, s->measurement.next_gain, sizeof(s->next.gain));
            s->op = AUTO_RANGE;
        }
    }

    int ret;
    switch (s->state) {
    case MEASURING:
        if (s->op == DVM_CMD_STOP || s->op == CALIBRATION) {
            ret = dvm_acquisition_stop(&s->acquisition);
            if (ret < 0) {
                if (s->op == CALIBRATION)
                    return ret;
                complete(s, ret);
                return 0;
            }
            s->state = STOPPING;
            return 0;
        }
        break;
    case STOPPING:
        if (dvm_link_borrowed(&s->link) || !dvm_acquisition_drained(&s->acquisition))
            return 0;
        dvm_acquisition_reset(&s->acquisition, dvm_scan_mask(&s->config));
        s->state = IDLE;
        break;
    case CALIBRATING:
        return advance_calibration(s);
    case IDLE:
        break;
    }
    if (!s->op || !dvm_link_idle(&s->link))
        return 0;

    int result = 0;
    switch (s->op) {
    case CALIBRATION:
        s->state = CALIBRATING;
        return advance_calibration(s);
    case DVM_CMD_SET:
    case AUTO_RANGE:
        ret = apply_config(s, &result);
        if (ret < 0)
            return ret;
        break;
    case DVM_CMD_START:
        if (s->state == IDLE) {
            result = start_measurement(s);
            if (result == 0)
                s->link.gap = false;
        } else if (s->link.paused) {
            result = dvm_acquisition_resume(&s->acquisition, dvm_scan_mask(&s->config));
            if (result == 0)
                s->link.gap = true;
        }
        if (result == 0)
            dvm_link_pause(&s->link, false);
        break;
    case DVM_CMD_PAUSE_DATA:
        dvm_link_pause(&s->link, true);
        break;
    case DVM_CMD_STOP:
        break; /* STOPPING already delivered the remaining samples. */
    }
    complete(s, result);
    return 0;
}

static int receive_ready(struct service* s, const struct pollfd fds[IO_COUNT])
{
    /* Detect control disconnect before any ADC or calibration side effects. */
    if (fds[IO_UART].revents & (POLLERR | POLLHUP | POLLNVAL))
        return -EIO;
    int ret = dvm_acquisition_receive(&s->acquisition, fds[IO_ADC].revents);
    if (ret < 0) {
        if (s->state != CALIBRATING)
            return ret;
        ret = dvm_cal_abort(&s->calibration, &s->acquisition, &s->config, ret);
        if (ret < 0)
            return ret;
        if (ret > 0)
            complete(s, 0);
    }
    struct request cmd;
    ret = dvm_link_receive(&s->link, fds[IO_UART].revents,
        fds[IO_SHELL].revents, cmd.body);
    if (ret < 0)
        return ret;
    if (ret > 0) {
        cmd.len = ret;
        receive_command(s, &cmd);
    }
    return 0;
}

/* The transport may still own the previous span. Never advance the
 * acquisition queue until the outstanding DATA frame has finished.
 */
static int consume_samples(struct service* s)
{
    struct dvm_acquisition_span span;
    while (!dvm_link_borrowed(&s->link) && dvm_acquisition_next(&s->acquisition, &span)) {
        switch (s->state) {
        case CALIBRATING: {
            int ret = dvm_cal_consume(&s->calibration, &s->acquisition, &span);
            if (ret < 0)
                return ret;
            break;
        }
        case MEASURING:
        case STOPPING:
            s->link.gap |= span.gap || span.invalid;
            if (dvm_measurement_consume(&s->measurement, &s->config, &s->calibration,
                    &span, dvm_link_enabled(&s->link), s->state == MEASURING && !s->op))
                dvm_link_data(&s->link, &span, s->generation, !(s->config.flags & DVM_CONFIG_RAW));
            break;
        case IDLE:
            break;
        }
    }
    return 0;
}

int dvm_run(void)
{
    struct service* s = &g_dvm;
    memset(s, 0, sizeof(*s));
    s->config = dvm_default_config();
    dvm_measurement_reset(&s->measurement, &s->config);
    int ret = dvm_acquisition_open(&s->acquisition);
    if (ret < 0)
        return ret;
    dvm_cal_load(&s->calibration);
    ret = dvm_acquisition_configure(&s->acquisition, &s->config, NULL);
    if (ret < 0)
        goto out;
    dvm_cal_select(&s->calibration, s->config.rate_mhz);
    ret = dvm_link_open(&s->link);
    if (ret < 0)
        goto out;
    ret = start_measurement(s);
    if (ret < 0)
        goto out;

#ifdef CONFIG_NSH_LIBRARY
    dvm_cal_local_online(true);
#endif
    state_changed(s);
    for (;;) {
        /* Modules own I/O readiness, software-ready work and deadlines. */
        struct pollfd fds[IO_COUNT];
        int timeout = dvm_link_poll(&s->link, &fds[IO_UART], &fds[IO_SHELL], LOCAL_POLL_MS);
        timeout = dvm_acquisition_poll(&s->acquisition, &fds[IO_ADC],
            dvm_link_borrowed(&s->link), timeout);
        timeout = dvm_cal_timeout(&s->calibration, timeout);
        if (s->op && s->state != CALIBRATING && s->state != STOPPING
            && dvm_link_idle(&s->link))
            timeout = 0;
        ret = poll(fds, IO_COUNT, timeout);
        if (ret < 0 && errno != EINTR) {
            ret = -errno;
            break;
        }
        if (ret < 0) {
            /* Signals are not readiness. Still advance work and deadlines. */
            fds[IO_UART].revents = 0;
        } else {
            ret = receive_ready(s, fds);
            if (ret < 0)
                break;
        }

        ret = advance_state(s);
        if (ret < 0)
            break;
        ret = consume_samples(s);
        if (ret < 0)
            break;

        /* A single writer handles all packet types and releases each loan.
         * Its completion is the next loop's state-transition opportunity.
         */
        ret = dvm_link_transmit(&s->link, fds[IO_UART].revents);
        if (ret < 0)
            break;
    }
#ifdef CONFIG_NSH_LIBRARY
    dvm_cal_local_online(false);
#endif
out:
    dvm_link_close(&s->link);
    int stopped = dvm_acquisition_close(&s->acquisition);
    if (stopped < 0)
        dvmerror("dvm", "ADC stop failed during cleanup: %d\n", stopped);
    return ret < 0 ? ret : stopped;
}
