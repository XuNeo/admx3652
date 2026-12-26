#include "acquisition.h"
#include "config.h"

#include <errno.h>

#include <nuttx/clock.h>

#define ADC_FULL_CODE 0xffffffu
#define BATCH_TIMEOUT_MS 10
#define DISCARD_RECORDS 8
#define NO_CHANNEL 0xff

_Static_assert(sizeof(struct adc_msg_s) == DVM_RECORD_SIZE, "ADC record size");

static void clear_batch(struct dvm_acquisition_batch* b)
{
    b->used = b->sent = 0;
    b->dropped_after = 0;
    b->gap_after = false;
}

void dvm_acquisition_reset(struct dvm_acquisition* m, uint8_t channel_mask)
{
    clear_batch(&m->batches[0]);
    clear_batch(&m->batches[1]);
    m->fill_started = 0;
    m->head = m->ready = 0;
    m->channel_mask = channel_mask;
    m->expected = NO_CHANNEL;
    m->fifo_empty = false;
    if (m->state != DVM_ACQ_SAMPLING)
        m->state = DVM_ACQ_STOPPED;
}

int dvm_acquisition_open(struct dvm_acquisition* m)
{
    return dvm_adc_initialize(&m->adc);
}

int dvm_acquisition_close(struct dvm_acquisition* m)
{
    if (!m->adc)
        return 0;
    int ret = dvm_adc_stop(m->adc);
    dvm_adc_deinitialize(m->adc);
    m->adc = NULL;
    m->state = DVM_ACQ_STOPPED;
    return ret;
}

int dvm_acquisition_configure(struct dvm_acquisition* m, struct dvm_config* cfg,
    const struct dvm_config* previous)
{
    int ret = dvm_reconfigure(m->adc, cfg, previous);
    if (ret == 0) {
        m->state = DVM_ACQ_STOPPED;
        dvm_acquisition_reset(m, dvm_scan_mask(cfg));
    }
    return ret;
}

int dvm_acquisition_start(struct dvm_acquisition* m, uint8_t channel_mask,
    dvm_adc_early_cb_t callback)
{
    int ret = dvm_adc_start(m->adc, callback);
    if (ret == 0) {
        m->state = DVM_ACQ_SAMPLING;
        dvm_acquisition_reset(m, channel_mask);
    }
    return ret;
}

int dvm_acquisition_stop(struct dvm_acquisition* m)
{
    int ret = dvm_adc_stop(m->adc);
    if (ret == 0 && m->state == DVM_ACQ_SAMPLING)
        m->state = DVM_ACQ_DRAINING;
    return ret;
}

int dvm_acquisition_resume(struct dvm_acquisition* m, uint8_t channel_mask)
{
    int ret = dvm_adc_reset_fifo(m->adc);
    if (ret == 0)
        dvm_acquisition_reset(m, channel_mask);
    return ret;
}

static struct dvm_acquisition_batch* fill_batch(struct dvm_acquisition* m)
{
    return &m->batches[(m->head + m->ready) & 1];
}

static void seal_batch(struct dvm_acquisition* m, const struct dvm_acquisition_batch* b)
{
    if (b->used || b->gap_after)
        m->ready++;
}

static int fill_adc(struct dvm_acquisition* m, dvm_adc_t* adc, bool draining)
{
    struct dvm_acquisition_batch* b = fill_batch(m);
    size_t space = (DVM_BATCH_RECORDS - b->used) * DVM_RECORD_SIZE;
    ssize_t n = dvm_adc_read(adc, b->records + b->used, space);

    if (n > 0) {
        if (!b->used)
            m->fill_started = clock_systime_ticks();
        b->used += n / DVM_RECORD_SIZE;
        if (b->used == DVM_BATCH_RECORDS)
            seal_batch(m, b);
    } else if (n == -EIO) {
        /* The ADC reports overrun after returning the available FIFO records.
         * The number of lost conversions is unknown.
         */
        b->gap_after = true;
        seal_batch(m, b);
    } else if (n == 0 || n == -EAGAIN) {
        if (draining) {
            m->fifo_empty = true;
            seal_batch(m, b);
        }
    } else if (n != -EINTR) {
        return (int)n;
    }
    return 0;
}

static int discard_adc(struct dvm_acquisition* m, dvm_adc_t* adc)
{
    struct adc_msg_s scratch[DISCARD_RECORDS];
    struct dvm_acquisition_batch* last = &m->batches[m->head ^ 1];
    ssize_t n = dvm_adc_read(adc, scratch, sizeof(scratch));

    if (n > 0) {
        /* Count these losses after both queued batches, not at the next span.
         * Keep GAP even when the 16-bit count wraps to zero.
         */
        last->dropped_after += n / DVM_RECORD_SIZE;
        last->gap_after = true;
    } else if (n == -EIO) {
        last->gap_after = true;
    } else if (n < 0 && n != -EAGAIN && n != -EINTR) {
        return (int)n;
    }
    return 0;
}

bool dvm_acquisition_drained(const struct dvm_acquisition* m)
{
    return m->fifo_empty && !m->ready;
}

int dvm_acquisition_poll(struct dvm_acquisition* m, struct pollfd* fd,
    bool borrowed, int timeout_ms)
{
    *fd = (struct pollfd) {
        .fd = m->state == DVM_ACQ_SAMPLING ? dvm_adc_fd(m->adc) : -1,
        .events = POLLIN,
    };
    if (m->ready < 2) {
        const struct dvm_acquisition_batch* b = fill_batch(m);
        if (b->used) {
            clock_t age = clock_systime_ticks() - m->fill_started;
            if (age >= MSEC2TICK(BATCH_TIMEOUT_MS)) {
                seal_batch(m, b);
                timeout_ms = 0;
            } else {
                int remaining = TICK2MSEC(MSEC2TICK(BATCH_TIMEOUT_MS) - age) + 1;
                if (timeout_ms < 0 || remaining < timeout_ms)
                    timeout_ms = remaining;
            }
        }
    }
    if (!borrowed && m->ready)
        return 0;
    if (m->state == DVM_ACQ_DRAINING) {
        if (!m->fifo_empty && m->ready < 2)
            return 0;
        if (!borrowed && dvm_acquisition_drained(m))
            return 0;
    }
    return timeout_ms;
}

int dvm_acquisition_receive(struct dvm_acquisition* m, short revents)
{
    if (revents & (POLLERR | POLLHUP | POLLNVAL))
        return -EIO;
    if (m->state == DVM_ACQ_DRAINING) {
        if (m->fifo_empty || m->ready == 2)
            return 0;
        return fill_adc(m, m->adc, true);
    }
    if (m->state != DVM_ACQ_SAMPLING || !(revents & POLLIN))
        return 0;
    if (m->ready == 2)
        return discard_adc(m, m->adc);
    return fill_adc(m, m->adc, false);
}

static uint8_t next_channel(uint8_t mask, uint8_t ch)
{
    /* Only called for an enabled channel, so mask cannot be zero. */
    unsigned int higher = mask & (UINT32_MAX << (ch + 1));
    return __builtin_ctz(higher ? higher : mask);
}

bool dvm_acquisition_next(struct dvm_acquisition* m, struct dvm_acquisition_span* span)
{
    while (m->ready) {
        struct dvm_acquisition_batch* b = &m->batches[m->head];
        if (b->sent == b->used) {
            bool gap = b->gap_after;
            if (gap) {
                m->sequence += b->dropped_after;
                m->expected = NO_CHANNEL;
            }
            clear_batch(b);
            m->head ^= 1;
            m->ready--;
            if (gap) {
                *span = (struct dvm_acquisition_span) { .sequence = m->sequence, .gap = true };
                return true;
            }
            continue;
        }

        uint8_t first = b->sent;
        uint8_t end = first;
        uint8_t mask = m->channel_mask;
        uint8_t expected = m->expected;
        bool gap = false;
        bool invalid = false;

        for (; end < b->used; end++) {
            const struct adc_msg_s* r = &b->records[end];
            uint8_t ch = r->am_channel;
            bool valid_slot = ch < 8 && (mask & (1u << ch));
            bool valid = valid_slot && (uint32_t)r->am_data <= ADC_FULL_CODE;
            bool out_of_order = expected != NO_CHANNEL && ch != expected;
            if (!valid || out_of_order) {
                if (end != first)
                    break;
                /* A mismatch gives no exact loss count. An invalid record consumes
                 * one sequence slot and is returned unchanged for the consumer.
                 */
                gap = true;
                if (!valid) {
                    invalid = true;
                    expected = NO_CHANNEL;
                    end++;
                    break;
                }
            }
            expected = next_channel(mask, ch);
        }

        uint8_t count = end - first;
        *span = (struct dvm_acquisition_span) {
            .records = b->records + first,
            .count = count,
            .sequence = m->sequence,
            .gap = gap,
            .invalid = invalid,
        };
        m->sequence += count;
        m->expected = expected;
        b->sent = end;
        return true;
    }
    return false;
}
