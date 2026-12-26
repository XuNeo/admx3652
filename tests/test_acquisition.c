#include "acquisition.h"
#include "config.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

struct dvm_adc_s {
    const struct adc_msg_s* records;
    ssize_t result;
    size_t calls;
    const void* destination;
    size_t capacity;
    unsigned int starts;
    unsigned int stops;
    unsigned int resets;
    unsigned int configurations;
    unsigned int closes;
    dvm_adc_early_cb_t callback;
    const struct dvm_config* previous;
    int start_error;
    int stop_error;
    int reset_error;
    int config_error;
};

enum { ADC_FD = 17 };

static clock_t ticks;
static dvm_adc_t open_adc;
static int open_error;
static unsigned int opens;

int dvm_adc_initialize(dvm_adc_t** out)
{
    opens++;
    if (open_error)
        return open_error;
    *out = &open_adc;
    return 0;
}

void dvm_adc_deinitialize(dvm_adc_t* adc)
{
    assert(adc == &open_adc && adc->stops > adc->closes);
    adc->closes++;
}

int dvm_adc_start(dvm_adc_t* adc, dvm_adc_early_cb_t callback)
{
    adc->starts++;
    adc->callback = callback;
    return adc->start_error;
}

int dvm_adc_stop(dvm_adc_t* adc)
{
    adc->stops++;
    return adc->stop_error;
}

int dvm_adc_reset_fifo(dvm_adc_t* adc)
{
    adc->resets++;
    return adc->reset_error;
}

int dvm_adc_fd(const dvm_adc_t* adc)
{
    assert(adc);
    return ADC_FD;
}

int dvm_reconfigure(dvm_adc_t* adc, struct dvm_config* cfg,
    const struct dvm_config* previous)
{
    adc->configurations++;
    adc->previous = previous;
    if (adc->config_error)
        return adc->config_error;
    cfg->count = cfg->channels ? 8 : 1;
    cfg->rate_mhz = cfg->request_mhz;
    return 0;
}

uint8_t dvm_scan_mask(const struct dvm_config* cfg)
{
    return (1u << cfg->count) - 1;
}

static void expect_poll(struct dvm_acquisition* m, bool borrowed, int timeout,
    int expected, int fd)
{
    struct pollfd pollfd = { .fd = 999, .revents = POLLERR };
    assert(dvm_acquisition_poll(m, &pollfd, borrowed, timeout) == expected);
    assert(pollfd.fd == fd && pollfd.events == POLLIN && pollfd.revents == 0);
}

clock_t clock_systime_ticks(void)
{
    return ticks;
}

ssize_t dvm_adc_read(dvm_adc_t* adc, void* buf, size_t bytes)
{
    adc->calls++;
    adc->capacity = bytes;
    adc->destination = buf;
    if (adc->result > 0) {
        assert((size_t)adc->result <= bytes);
        memcpy(buf, adc->records, adc->result);
    }
    return adc->result;
}

static void expect_span(struct dvm_acquisition* m, uint16_t sequence, uint8_t count,
    bool gap, bool invalid, struct dvm_acquisition_span* span)
{
    assert(dvm_acquisition_next(m, span));
    assert(span->sequence == sequence && span->count == count);
    assert(span->gap == gap && span->invalid == invalid);
    assert((span->records != NULL) == (count != 0));
}

static void test_split_and_timeout(void)
{
    static const struct adc_msg_s records[] = {
        { 0, 1 },
        { 1, 2 },
        { 1, 3 },
        { 0, 4 },
        { 1, 1u << 30 },
        { 0, 0xffffff },
    };
    dvm_adc_t adc = { .records = records, .result = sizeof(records) };
    struct dvm_acquisition m = { .adc = &adc, .sequence = UINT16_MAX - 1 };
    struct dvm_acquisition_span span;

    assert(dvm_acquisition_start(&m, 3, NULL) == 0);
    ticks = 100;
    assert(dvm_acquisition_receive(&m, POLLIN) == 0);
    assert(!dvm_acquisition_next(&m, &span));
    expect_poll(&m, false, 1, 1, ADC_FD);
    expect_poll(&m, false, -1, 11, ADC_FD);
    ticks += 10;
    expect_poll(&m, false, 30, 0, ADC_FD);

    expect_span(&m, UINT16_MAX - 1, 2, false, false, &span);
    struct adc_msg_s* base = span.records;
    expect_span(&m, 0, 2, true, false, &span); /* A mismatch adds no slots. */
    assert(span.records == base + 2);
    expect_span(&m, 2, 1, true, true, &span);
    assert(span.records == base + 4 && span.records->am_data == (1u << 30));
    expect_span(&m, 3, 1, false, false, &span);
    assert(span.records == base + 5 && span.records->am_data == 0xffffff);
    assert(!dvm_acquisition_next(&m, &span));
    assert(m.sequence == 4);
}

static void test_backpressure_and_drain(void)
{
    static const struct adc_msg_s records[DVM_BATCH_RECORDS] = {
        [DVM_BATCH_RECORDS - 1] = { 0, 123 },
    };
    static const struct adc_msg_s discarded[8] = { { 0, 456 } };
    dvm_adc_t adc = { .records = records, .result = sizeof(records) };
    struct dvm_acquisition m = { .adc = &adc };
    struct dvm_acquisition_span span;

    assert(dvm_acquisition_start(&m, 1, NULL) == 0);
    assert(dvm_acquisition_receive(&m, POLLIN) == 0);
    assert(dvm_acquisition_receive(&m, POLLIN) == 0);
    expect_poll(&m, false, 30, 0, ADC_FD);
    expect_span(&m, 0, 64, false, false, &span);
    expect_poll(&m, true, 30, 30, ADC_FD);
    assert(dvm_acquisition_receive(&m, 0) == 0 && adc.calls == 2);

    adc.records = discarded;
    adc.result = sizeof(discarded);
    assert(dvm_acquisition_receive(&m, POLLIN) == 0);
    adc.result = -EIO;
    assert(dvm_acquisition_receive(&m, POLLIN) == 0);
    assert(span.records[0].am_data == 0 && span.records[63].am_data == 123);

    assert(dvm_acquisition_stop(&m) == 0);
    expect_poll(&m, true, 30, 30, -1); /* Both batches occupied. */
    assert(dvm_acquisition_receive(&m, POLLIN) == 0 && adc.calls == 4);
    assert(m.sequence == 64); /* Poll must not release or advance a span. */
    expect_span(&m, 64, 64, false, false, &span);
    assert(span.records[0].am_data == 0 && span.records[63].am_data == 123);
    expect_poll(&m, true, 30, 0, -1);
    adc.result = 2 * DVM_RECORD_SIZE;
    assert(dvm_acquisition_receive(&m, 0) == 0);
    adc.result = -EINTR;
    assert(dvm_acquisition_receive(&m, 0) == 0);
    expect_poll(&m, true, 30, 0, -1);
    adc.result = -EAGAIN;
    assert(dvm_acquisition_receive(&m, 0) == 0);
    assert(!dvm_acquisition_drained(&m));
    expect_poll(&m, true, 30, 30, -1);
    expect_span(&m, 136, 0, true, false, &span);
    expect_span(&m, 136, 2, false, false, &span);
    assert(span.records[0].am_data == 456 && span.records[1].am_data == 0);
    assert(!dvm_acquisition_drained(&m));
    assert(!dvm_acquisition_next(&m, &span) && dvm_acquisition_drained(&m));
    expect_poll(&m, false, 30, 0, -1);
}

static void test_read_errors_and_reset(void)
{
    static const struct adc_msg_s records[] = { { 0, 123 }, { 0xff, 456 } };
    dvm_adc_t adc = { .records = records, .result = sizeof(records) };
    struct dvm_acquisition m = { .adc = &adc };
    struct dvm_acquisition_span span;

    assert(dvm_acquisition_start(&m, 0, NULL) == 0); /* No valid slots. */
    assert(dvm_acquisition_stop(&m) == 0);
    assert(dvm_acquisition_receive(&m, 0) == 0);
    adc.result = -EIO;
    assert(dvm_acquisition_receive(&m, 0) == 0);
    expect_poll(&m, true, 30, 0, -1);
    expect_span(&m, 0, 1, true, true, &span);
    expect_span(&m, 1, 1, true, true, &span);
    expect_span(&m, 2, 0, true, false, &span); /* EIO adds no slots. */

    adc.result = -EPROTO;
    assert(dvm_acquisition_receive(&m, 0) == -EPROTO);
    adc.result = 0;
    assert(dvm_acquisition_receive(&m, 0) == 0);
    assert(dvm_acquisition_drained(&m));

    assert(dvm_acquisition_start(&m, 1, NULL) == 0);
    adc.result = DVM_RECORD_SIZE;
    assert(dvm_acquisition_receive(&m, POLLIN) == 0);
    adc.result = -EIO;
    assert(dvm_acquisition_receive(&m, POLLIN) == 0);
    dvm_acquisition_reset(&m, 1); /* Discard pending sample and overrun marker. */
    assert(!dvm_acquisition_drained(&m));
    expect_poll(&m, false, 30, 30, ADC_FD);
    assert(!dvm_acquisition_next(&m, &span) && m.sequence == 2);
}

static void test_adc_scan_order(void)
{
    static const struct adc_msg_s records[] = {
        { 5, 1 },
        { 0, 2 },
        { 2, 3 },
        { 5, 4 },
        { 0, 5 },
    };
    dvm_adc_t adc = { .records = records, .result = sizeof(records) };
    struct dvm_acquisition m = { .adc = &adc };
    struct dvm_acquisition_span span;

    assert(dvm_acquisition_start(&m, (1u << 0) | (1u << 2) | (1u << 5), NULL) == 0);
    assert(dvm_acquisition_stop(&m) == 0);
    assert(dvm_acquisition_receive(&m, 0) == 0);
    const void* destination = adc.destination;
    adc.result = -EAGAIN;
    assert(dvm_acquisition_receive(&m, 0) == 0);
    expect_span(&m, 0, 5, false, false, &span);
    assert(span.records == destination && !memcmp(span.records, records, sizeof(records)));
    assert(!dvm_acquisition_next(&m, &span) && dvm_acquisition_drained(&m));
}

static void early_callback(uint8_t slot)
{
    (void)slot;
    assert(false); /* Hardware triggers the callback, not acquisition. */
}

static void test_lifecycle_failures(void)
{
    static const struct adc_msg_s record = { 0, 123 };
    dvm_adc_t adc = { .records = &record, .result = sizeof(record) };
    struct dvm_acquisition m = { .adc = &adc, .sequence = 10 };
    struct dvm_config previous = { .count = 1 };
    struct dvm_config cfg = { .channels = 1, .request_mhz = 12500000 };
    struct dvm_acquisition_span span;

    adc.start_error = -EACCES;
    assert(dvm_acquisition_start(&m, 1, early_callback) == -EACCES);
    assert(adc.starts == 1 && adc.callback == early_callback && m.sequence == 10);
    expect_poll(&m, false, 30, 30, -1);
    assert(dvm_acquisition_receive(&m, POLLIN) == 0 && adc.calls == 0);

    adc.start_error = 0;
    assert(dvm_acquisition_start(&m, 1, early_callback) == 0);
    adc.stop_error = -EIO;
    assert(dvm_acquisition_stop(&m) == -EIO && adc.stops == 1);
    expect_poll(&m, false, 30, 30, ADC_FD);
    assert(dvm_acquisition_receive(&m, 0) == 0 && adc.calls == 0);
    assert(dvm_acquisition_receive(&m, POLLIN) == 0 && adc.calls == 1);
    const void* destination = adc.destination;

    adc.config_error = -EINVAL;
    assert(dvm_acquisition_configure(&m, &cfg, &previous) == -EINVAL);
    assert(adc.previous == &previous && adc.configurations == 1);
    expect_poll(&m, false, 30, 11, ADC_FD);
    ticks += 10;
    expect_poll(&m, false, 30, 0, ADC_FD);
    expect_span(&m, 10, 1, false, false, &span);
    assert(span.records == destination && span.records[0].am_data == 123);
    assert(!dvm_acquisition_next(&m, &span));

    assert(dvm_acquisition_receive(&m, POLLIN) == 0 && adc.calls == 2);
    adc.config_error = 0;
    assert(dvm_acquisition_configure(&m, &cfg, &previous) == 0);
    assert(cfg.count == 8 && cfg.rate_mhz == cfg.request_mhz && adc.configurations == 2);
    expect_poll(&m, false, 30, 30, -1);
    assert(dvm_acquisition_receive(&m, POLLIN) == 0 && adc.calls == 2);
    assert(!dvm_acquisition_next(&m, &span) && m.sequence == 11);
    assert(adc.starts == 2 && adc.stops == 1 && adc.resets == 0);
}

static void test_resume_and_eight_slots(void)
{
    struct adc_msg_s records[DVM_BATCH_RECORDS];
    for (uint8_t i = 0; i < DVM_BATCH_RECORDS; i++)
        records[i] = (struct adc_msg_s) { (6 + i) % 8, i + 100 };

    dvm_adc_t adc = { .records = records, .result = sizeof(records) };
    struct dvm_acquisition m = { .adc = &adc, .sequence = 20 };
    struct dvm_acquisition_span span;

    assert(dvm_acquisition_start(&m, 1, NULL) == 0);
    assert(dvm_acquisition_receive(&m, POLLIN) == 0);
    adc.reset_error = -EIO;
    assert(dvm_acquisition_resume(&m, UINT8_MAX) == -EIO);
    expect_poll(&m, false, -1, 0, ADC_FD);
    expect_span(&m, 20, 1, true, true, &span); /* Failed resume retains old mask and data. */
    assert(span.records->am_channel == 6);

    /* Consume/release all old spans before resuming DATA. */
    while (dvm_acquisition_next(&m, &span)) { }
    uint16_t sequence = m.sequence;
    assert(sequence == 20 + DVM_BATCH_RECORDS);
    assert(dvm_acquisition_receive(&m, POLLIN) == 0); /* Pending old DATA is discarded. */
    adc.reset_error = 0;
    assert(dvm_acquisition_resume(&m, UINT8_MAX) == 0);
    assert(adc.resets == 2 && adc.starts == 1 && adc.stops == 0 && adc.configurations == 0);
    expect_poll(&m, false, 50, 50, ADC_FD);
    assert(!dvm_acquisition_next(&m, &span) && m.sequence == sequence);

    for (unsigned int batch = 0; batch < 2; batch++) {
        assert(dvm_acquisition_receive(&m, POLLIN) == 0);
        assert(adc.capacity == sizeof(records));
        expect_span(&m, sequence, DVM_BATCH_RECORDS, false, false, &span);
        assert(span.records == adc.destination && !memcmp(span.records, records, sizeof(records)));
        expect_poll(&m, true, 50, 50, ADC_FD);
        sequence += DVM_BATCH_RECORDS;
        assert(m.sequence == sequence && !memcmp(span.records, records, sizeof(records)));
        assert(!dvm_acquisition_next(&m, &span));
    }
}

static void test_open_close(void)
{
    struct dvm_acquisition m = { 0 };
    open_error = -ENODEV;
    assert(dvm_acquisition_open(&m) == -ENODEV);
    assert(dvm_acquisition_close(&m) == 0 && opens == 1 && open_adc.closes == 0);

    open_error = 0;
    assert(dvm_acquisition_open(&m) == 0 && opens == 2);
    assert(dvm_acquisition_start(&m, 1, NULL) == 0 && open_adc.starts == 1);
    open_adc.stop_error = -EIO;
    assert(dvm_acquisition_close(&m) == -EIO);
    assert(open_adc.closes == 1 && open_adc.stops == 1);
    expect_poll(&m, false, 30, 30, -1);
    assert(dvm_acquisition_receive(&m, POLLIN) == 0 && open_adc.calls == 0);
    assert(dvm_acquisition_close(&m) == 0 && open_adc.closes == 1 && open_adc.stops == 1);

    open_adc.stop_error = 0;
    assert(dvm_acquisition_open(&m) == 0 && opens == 3);
    assert(dvm_acquisition_close(&m) == 0 && open_adc.closes == 2 && open_adc.stops == 2);
}

int main(void)
{
    test_split_and_timeout();
    test_backpressure_and_drain();
    test_read_errors_and_reset();
    test_adc_scan_order();
    test_lifecycle_failures();
    test_resume_and_eight_slots();
    test_open_close();
    puts("acquisition: 7 tests passed");
    return 0;
}
