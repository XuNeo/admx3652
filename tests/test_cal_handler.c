#include "acquisition.h"
#include "cal/handler.h"
#include "cal/tables.h"
#include "config.h"

#include <assert.h>
#include <errno.h>
#include <nuttx/clock.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static unsigned int saves;
static bool capturing;
static ssize_t tail;
static bool save_error;
static bool load_error;
static int unavailable_channel = -1;
static bool publish_on_error;
static unsigned int loads;
static struct dvm_cal_store persisted[2];
static struct dvm_config calibration_configs[3];
static unsigned int calibration_config_count;
static const struct dvm_config* normal_config;
static const struct dvm_calibration* save_watch;
static struct dvm_cal_store before_save[2];
/* Each external calibration phase discards 16 conversions and averages 64. */
#define STEP_SAMPLES (16u + 64u)
static struct adc_msg_s fifo[STEP_SAMPLES + 1];
static size_t fifo_count;
static size_t fifo_read;
static clock_t now = 1;
static unsigned int self_steps_logged;
static bool self_save_logged;
static bool self_saturation_logged;
static bool self_save_failure_logged;
static bool watch_self_log;
static const char* const* expected_external_steps;
static unsigned int external_steps_logged;
static bool external_save_logged;
static bool external_gap_logged;

void test_cal_log(const char* format, ...)
{
    char text[100];
    va_list ap;
    va_start(ap, format);
    vsnprintf(text, sizeof(text), format, ap);
    va_end(ap);
    if (!strncmp(text, "[cal] CH1 ext x", 15)) {
        assert(!capturing && expected_external_steps && external_steps_logged < 3);
        assert(!strcmp(text + 14, expected_external_steps[external_steps_logged++]));
    } else if (strstr(text, "CH1 ext: saving")) {
        assert(!capturing && expected_external_steps && external_steps_logged == 3);
        external_save_logged = true;
    } else if (strstr(text, "CH1 ext: ADC gap or invalid sample")) {
        external_gap_logged = true;
    }

    if (!watch_self_log)
        return;

    if (!strncmp(text, "[cal] CH0 self ", 15)) {
        static const char* const phases[] = { "low-before", " high ", "low-after" };
        char prefix[36];
        snprintf(prefix, sizeof(prefix), "[cal] CH0 self %u/10 DAC ", self_steps_logged / 3 + 1);
        assert(!capturing && !strncmp(text, prefix, strlen(prefix)));
        assert(strstr(text, phases[self_steps_logged % 3]));
        assert(strstr(text, self_steps_logged % 3 == 1 ? "12500000 mHz" : "49960 mHz"));
        self_steps_logged++;
    } else if (strstr(text, "self: saving")) {
        assert(!capturing && self_steps_logged == 30);
        self_save_logged = true;
    } else if (strstr(text, "ADC code saturated")) {
        self_saturation_logged = true;
    } else if (strstr(text, "self: save failed:")) {
        self_save_failure_logged = true;
    }
}

/* In-memory publication stub only; the store unit tests exercise real I/O. */
static void reset_storage(void)
{
    assert(!capturing);
    memset(persisted, 0, sizeof(persisted));
    save_error = load_error = publish_on_error = false;
    unavailable_channel = -1;
    normal_config = NULL;
    save_watch = NULL;
    calibration_config_count = 0;
    fifo_count = fifo_read = 0;
    tail = -EAGAIN;
    now = 1;
}

clock_t clock_systime_ticks(void)
{
    return now;
}

int dvm_cal_store_load(struct dvm_cal_store* store, uint8_t channel)
{
    loads++;
    if (load_error || channel == unavailable_channel)
        return -EIO;
    *store = persisted[channel];
    return 0;
}

int dvm_cal_store_save(const struct dvm_cal_store* store, uint8_t channel)
{
    if (save_watch) {
        assert(memcmp(&save_watch->active, &before_save, sizeof(before_save)) == 0);
        assert(!capturing);
    }
    saves++;
    if (!save_error || publish_on_error)
        persisted[channel] = *store;
    return save_error ? -EIO : 0;
}

int dvm_cal_store_point(struct dvm_cal_store* store,
    uint8_t gain, uint32_t code, uint32_t uv)
{
    uint8_t slot = DVM_CAL_MAX_POINTS;
    for (uint8_t i = 0; i < DVM_CAL_MAX_POINTS; i++) {
        if (!dvm_get_le32(store->points[i].uv) && slot == DVM_CAL_MAX_POINTS)
            slot = i;
        if (dvm_get_le32(store->points[i].uv) && store->points[i].gain == gain && dvm_get_le24(store->points[i].code) == code) {
            slot = i;
            break;
        }
    }
    if (slot == DVM_CAL_MAX_POINTS)
        return -ENOSPC;
    struct dvm_cal_point* point = &store->points[slot];
    dvm_put_le24(point->code, code);
    dvm_put_le32(point->uv, uv);
    point->gain = gain;
    return slot;
}

int dvm_cal_store_delete(struct dvm_cal_store* store,
    uint8_t gain, uint8_t slot)
{
    if (slot >= DVM_CAL_MAX_POINTS || store->points[slot].gain != gain || !dvm_get_le32(store->points[slot].uv))
        return -ENOENT;
    store->points[slot] = (struct dvm_cal_point) { 0 };
    return 0;
}

void dvm_cal_store_clear(struct dvm_cal_store* store,
    uint8_t gain, bool inl_only)
{
    for (uint8_t i = 0; i < DVM_CAL_MAX_POINTS; i++) {
        uint8_t point_gain = store->points[i].gain;
        if (gain == UINT8_MAX || point_gain == gain)
            store->points[i] = (struct dvm_cal_point) { 0 };
    }
    if (!inl_only) {
        store->valid_gains &= gain == UINT8_MAX ? 0 : ~(1u << gain);
        store->zero_ready = false;
        memset(store->pending_zero_code, 0,
            sizeof(store->pending_zero_code));
        for (uint8_t g = 0; g < 3; g++) {
            if (gain != UINT8_MAX && g != gain)
                continue;
            store->zero_code[g] = 0;
            store->reference_code[g] = 0;
            store->reference_uv[g] = 0;
            store->az_code[g] = 0;
        }
    }
}

struct dvm_adc_s {
    uint8_t unused;
};

static dvm_adc_t mock_adc;

static struct dvm_acquisition init_acquisition(uint16_t sequence)
{
    return (struct dvm_acquisition) { .adc = &mock_adc, .sequence = sequence };
}

int dvm_adc_fd(const dvm_adc_t* adc)
{
    assert(adc == &mock_adc && capturing);
    return 17;
}

int dvm_adc_initialize(dvm_adc_t** out)
{
    (void)out;
    assert(false); /* These cases seed the already-open ADC in the fixture. */
    return -EINVAL;
}

void dvm_adc_deinitialize(dvm_adc_t* adc)
{
    (void)adc;
    assert(false);
}

int dvm_adc_reset_fifo(dvm_adc_t* adc)
{
    (void)adc;
    assert(false); /* CAL starts a new phase; only DATA uses resume. */
    return -EINVAL;
}

int dvm_reconfigure(dvm_adc_t* adc, struct dvm_config* cfg,
    const struct dvm_config* previous)
{
    assert(adc == &mock_adc && !capturing && !previous);
    cfg->count = 1;
    cfg->rate_mhz = cfg->request_mhz == 50000 ? 49960 : cfg->request_mhz;
    if (normal_config && cfg != normal_config) {
        assert(calibration_config_count < 3);
        calibration_configs[calibration_config_count++] = *cfg;
    }
    return 0;
}

uint8_t dvm_scan_mask(const struct dvm_config* cfg)
{
    return (1u << cfg->count) - 1;
}

int dvm_adc_start(dvm_adc_t* adc, dvm_adc_early_cb_t cb)
{
    assert(adc == &mock_adc);
    assert(!capturing && !cb);
    capturing = true;
    return 0;
}

int dvm_adc_stop(dvm_adc_t* adc)
{
    assert(adc == &mock_adc);
    assert(capturing);
    capturing = false;
    return 0;
}

ssize_t dvm_adc_read(dvm_adc_t* adc, void* buf, size_t bytes)
{
    assert(adc == &mock_adc);
    if (fifo_read < fifo_count) {
        size_t count = bytes / sizeof(fifo[0]);
        if (count > fifo_count - fifo_read)
            count = fifo_count - fifo_read;
        assert(count > 0);
        memcpy(buf, fifo + fifo_read, count * sizeof(fifo[0]));
        fifo_read += count;
        return (ssize_t)(count * sizeof(fifo[0]));
    }
    assert(!capturing);
    ssize_t result = tail;
    tail = -EAGAIN;
    return result;
}

static void drain_fifo(struct dvm_calibration* cal, struct dvm_acquisition* acquisition);

static void external_request(struct dvm_calibration* cal, uint8_t channel, uint32_t uv, bool local)
{
    cal->request = (struct dvm_cal_request) { .op = DVM_CMD_CALIBRATE,
        .channel = channel,
        .gain = DVM_CAL_GAIN_AUTO,
        .reference_uv = uv };
    cal->local = local;
}

static void self_request(struct dvm_calibration* cal, uint8_t channel, bool local)
{
    cal->request = (struct dvm_cal_request) { .op = DVM_CMD_SELF_CAL,
        .channel = channel,
        .rate_mhz = 12500000 };
    cal->local = local;
}

static void run_zero(bool overrun)
{
    static const char* const steps[] = { "x0.1 zero\n", "x1 zero\n", "x10 zero\n" };
    expected_external_steps = steps;
    external_steps_logged = 0;
    external_save_logged = external_gap_logged = false;
    reset_storage();
    struct dvm_config normal = { .flags = DVM_CONFIG_CH0 };
    struct dvm_acquisition acquisition = init_acquisition(123);
    struct dvm_calibration cal = { 0 };
    unsigned int previous_saves = saves;
    assert(dvm_cal_load(&cal) == 0);
    external_request(&cal, 1, 0, true);
    assert(dvm_cal_handler_start(&cal, &acquisition, &normal) == 0);
    assert(dvm_cal_handler_active(&cal) && cal.local);

    struct adc_msg_s rows[STEP_SAMPLES];
    for (unsigned int i = 0; i < STEP_SAMPLES; i++)
        rows[i] = (struct adc_msg_s) { 0, 0x800000 + i };

    for (unsigned int step = 0; step < 3; step++) {
        struct dvm_acquisition_span span = { .records = rows, .count = 64 };
        assert(dvm_cal_consume(&cal, &acquisition, &span) == 0);
        span.records = rows + 64;
        span.count = STEP_SAMPLES - 64;
        assert(dvm_cal_consume(&cal, &acquisition, &span) == 0);
        assert(dvm_cal_handler_active(&cal) && !capturing);
        assert(saves == previous_saves);
        assert(dvm_cal_handler_advance(&cal, &acquisition, &normal) == 0);

        acquisition.sequence += span.count; /* As if this span came out of the FIFO. */
        tail = overrun && step == 2 ? -EIO : -EAGAIN;
        drain_fifo(&cal, &acquisition);

        assert(dvm_cal_handler_advance(&cal, &acquisition, &normal) == (step == 2));
    }

    assert(!dvm_cal_handler_active(&cal) && !capturing && acquisition.sequence == 123);
    assert(saves == previous_saves + !overrun);
    assert(cal.active[1].zero_ready == !overrun);
    assert(cal.job.report.reason == (overrun ? DVM_CAL_ADC_ERROR : DVM_CAL_OK));
    assert(external_steps_logged == 3);
    assert(external_save_logged == !overrun && external_gap_logged == overrun);
    expected_external_steps = NULL;
}

static void run_gain(bool fail_save)
{
    reset_storage();
    struct dvm_config normal = { .flags = DVM_CONFIG_CH0 };
    struct dvm_acquisition acquisition = init_acquisition(0);
    struct dvm_calibration cal = { 0 };
    unsigned int previous_saves = saves;
    assert(dvm_cal_load(&cal) == 0);
    external_request(&cal, 1, 2000000, false);
    assert(dvm_cal_handler_start(&cal, &acquisition, &normal) == 1);
    assert(cal.job.report.reason == DVM_CAL_ZERO_REQUIRED && !capturing);
    cal.active[0].zero_ready = true; /* CH0 zero does not authorize CH1. */
    assert(dvm_cal_handler_start(&cal, &acquisition, &normal) == 1);
    assert(cal.job.report.reason == DVM_CAL_ZERO_REQUIRED && !capturing);
    cal.active[1].zero_ready = true;
    for (unsigned int g = 0; g < 3; g++) {
        cal.active[0].pending_zero_code[g] = 0x800010;
        cal.active[1].pending_zero_code[g] = 0x800000;
    }
    assert(dvm_cal_handler_start(&cal, &acquisition, &normal) == 0);
    struct adc_msg_s rows[STEP_SAMPLES];
    for (unsigned int step = 0; step < 3; step++) {
        uint32_t code = step == 2 ? 0x800000 : 0x800000 + 2000000ull * 0x800000 / 2400000;
        for (unsigned int i = 0; i < STEP_SAMPLES; i++)
            rows[i] = (struct adc_msg_s) { 0, code };
        struct dvm_acquisition_span span = { .records = rows, .count = 64 };
        assert(dvm_cal_consume(&cal, &acquisition, &span) == 0);
        span.records = rows + 64;
        span.count = STEP_SAMPLES - 64;
        assert(dvm_cal_consume(&cal, &acquisition, &span) == 0);
        assert(!capturing && saves == previous_saves);
        tail = -EAGAIN;
        drain_fifo(&cal, &acquisition);
        save_error = fail_save && step == 2;
        assert(dvm_cal_handler_advance(&cal, &acquisition, &normal) == (step == 2));
        save_error = false;
    }
    assert(saves == previous_saves + 1);
    assert(cal.job.report.reason == (fail_save ? DVM_CAL_STORAGE_ERROR : DVM_CAL_OK));
    if (fail_save) {
        assert(!cal.active[1].zero_ready && cal.active[1].valid_gains == 0);
        return;
    }
    assert(cal.active[0].valid_gains == 0 && cal.active[1].valid_gains == 1);
    assert(cal.active[0].reference_uv[0] == 0 && cal.active[1].reference_uv[0] == 2000000);
    assert(cal.active[0].pending_zero_code[0] == 0x800010);
    assert(cal.job.report.raw_code[0] == INT32_MIN);
}

static void check_snapshot(void)
{
    struct dvm_calibration cal = { .storage_ready = { true, true } };
    uint8_t body[DVM_CAL_SNAPSHOT_SIZE];
    assert(dvm_cal_snapshot(&cal, 0, 0, body) == 0 && body[0] == 0);
    assert(dvm_cal_snapshot(&cal, 2, 0, body) == -EINVAL);
    cal.active[0].zero_ready = true;
    cal.active[0].pending_zero_code[0] = 0x800123;
    assert(dvm_cal_snapshot(&cal, 0, 0, body) == 0 && body[0] == 1);
    assert(dvm_get_le24(body + 1) == 0x800123 && dvm_get_le24(body + 4) == 0);
    cal.active[0].valid_gains = 1;
    cal.active[0].zero_code[0] = 0x800124;
    cal.active[0].reference_code[0] = 0xf12345;
    cal.active[0].reference_uv[0] = 2000009;
    cal.active[0].az_code[0] = 0x800321;
    assert(dvm_cal_snapshot(&cal, 0, 0, body) == 0 && body[0] == 3);
    assert(dvm_get_le24(body + 1) == 0x800124);
    assert(dvm_get_le24(body + 4) == 0xf12345);
    assert(dvm_get_le32(body + 7) == 2000009);
    assert(dvm_get_le24(body + 11) == 0x800321);
    assert(dvm_cal_snapshot(&cal, 1, 0, body) == 0 && body[0] == 0);
    cal.storage_ready[0] = false;
    assert(dvm_cal_snapshot(&cal, 0, 0, body) == -EIO);
}

static void check_bad_span(bool late, bool saturation)
{
    reset_storage();
    struct dvm_config normal = { .flags = DVM_CONFIG_CH0 };
    struct dvm_acquisition acquisition = init_acquisition(0);
    struct dvm_calibration cal = { 0 };
    unsigned int previous = saves;
    dvm_cal_load(&cal);
    external_request(&cal, 1, 0, false);
    assert(dvm_cal_handler_start(&cal, &acquisition, &normal) == 0);
    if (late) {
        struct adc_msg_s rows[64];
        for (unsigned int i = 0; i < 64; i++)
            rows[i] = (struct adc_msg_s) { 0, 0x800000 };
        struct dvm_acquisition_span valid = { .records = rows, .count = 64 };
        assert(dvm_cal_consume(&cal, &acquisition, &valid) == 0);
        valid.count = STEP_SAMPLES - 64;
        assert(dvm_cal_consume(&cal, &acquisition, &valid) == 0);
        assert(!capturing);
    }
    struct adc_msg_s bad = { saturation ? 0 : 1, saturation ? 0xffffff : 0x800000 };
    struct dvm_acquisition_span span = { .records = &bad, .count = 1, .invalid = false };
    assert(dvm_cal_consume(&cal, &acquisition, &span) == 0);
    tail = -EAGAIN;
    drain_fifo(&cal, &acquisition);
    assert(dvm_cal_handler_advance(&cal, &acquisition, &normal) == 1);
    assert(cal.job.report.reason == DVM_CAL_ADC_ERROR && saves == previous);
}

static void check_same_span_tail(void)
{
    struct dvm_config normal = { .flags = DVM_CONFIG_CH0 };
    for (unsigned int kind = 0; kind < 3; kind++) {
        reset_storage();
        struct dvm_acquisition acquisition = init_acquisition(0);
        struct dvm_calibration cal = { 0 };
        unsigned int previous = saves;
        assert(dvm_cal_load(&cal) == 0);
        external_request(&cal, 1, 0, false);
        assert(dvm_cal_handler_start(&cal, &acquisition, &normal) == 0);
        struct adc_msg_s rows[STEP_SAMPLES + 1];
        for (unsigned int i = 0; i < STEP_SAMPLES + 1; i++)
            rows[i] = (struct adc_msg_s) { 0, 0x800000 };
        if (kind == 0)
            rows[STEP_SAMPLES].am_channel = 1;
        else
            rows[STEP_SAMPLES].am_data = kind == 1 ? 0 : 0xffffff;
        struct dvm_acquisition_span span = { .records = rows, .count = 64 };
        assert(dvm_cal_consume(&cal, &acquisition, &span) == 0);
        span.records = rows + 64;
        span.count = STEP_SAMPLES - 64 + 1; /* The last record follows the completed step. */
        assert(dvm_cal_consume(&cal, &acquisition, &span) == 0);
        assert(cal.job.report.reason == DVM_CAL_ADC_ERROR && !capturing);
        tail = -EAGAIN;
        drain_fifo(&cal, &acquisition);
        assert(dvm_cal_handler_advance(&cal, &acquisition, &normal) == 1);
        assert(saves == previous && !dvm_cal_handler_active(&cal));
    }
}

static void check_timeout(void)
{
    reset_storage();
    struct dvm_config normal = { .flags = DVM_CONFIG_CH0 };
    struct dvm_acquisition acquisition = init_acquisition(0);
    struct dvm_calibration cal = { 0 };
    unsigned int previous = saves;
    assert(dvm_cal_load(&cal) == 0);
    external_request(&cal, 1, 0, false);
    assert(dvm_cal_handler_start(&cal, &acquisition, &normal) == 0);
    now += MSEC2TICK(3000) - 1;
    assert(dvm_cal_handler_advance(&cal, &acquisition, &normal) == 0);
    assert(capturing);
    now++;
    assert(dvm_cal_handler_advance(&cal, &acquisition, &normal) == 0);
    assert(!capturing);
    tail = -EAGAIN;
    drain_fifo(&cal, &acquisition);
    assert(dvm_cal_handler_advance(&cal, &acquisition, &normal) == 1);
    assert(cal.job.report.reason == DVM_CAL_ADC_ERROR && saves == previous);
    now = 1;
}

static void check_point_management(void)
{
    reset_storage();
    struct dvm_calibration cal = { .storage_ready = { true, true } };
    uint8_t body[DVM_CAL_SNAPSHOT_SIZE];
    cal.active[0].valid_gains = 1;
    cal.active[0].zero_ready = true;
    dvm_cal_store_point(&cal.active[0], 0, 0x900000, 250000);
    assert(dvm_cal_point(&cal, 0, 0, 0, body) == 0);
    assert(dvm_get_le32(body + 3) == 250000);
    assert(dvm_cal_point(&cal, 1, 0, 0, body) == 0);
    assert(dvm_get_le32(body + 3) == 0);
    assert(dvm_cal_manage(&cal, 0, 0, DVM_CAL_DELETE, 0) == 0);
    assert(dvm_cal_manage(&cal, 0, 0, DVM_CAL_DELETE, 0) == -ENOENT);
    dvm_cal_store_point(&cal.active[0], 0, 0x900000, 250000);
    save_error = true;
    assert(dvm_cal_manage(&cal, 0, 0, DVM_CAL_CLEAR, 1) == -EIO);
    save_error = false;
    assert(dvm_cal_manage(&cal, 0, 0, DVM_CAL_CLEAR, 2) == -EINVAL);
}

static const uint32_t nominal_uv[3] = { 2000000, 10000000, 200000 };
static const uint32_t full_uv[3] = { 2400000, 24000000, 240000 };

static uint32_t input_code(uint8_t gain, uint32_t uv)
{
    return 0x800000 + (uint64_t)uv * 0x800000 / full_uv[gain];
}

static void seed_base(void)
{
    reset_storage();

    for (uint8_t ch = 0; ch < 2; ch++) {
        persisted[ch].zero_ready = true;
        persisted[ch].valid_gains = 7;
        for (uint8_t gain = 0; gain < 3; gain++) {
            persisted[ch].pending_zero_code[gain] = 0x800045;
            persisted[ch].zero_code[gain] = 0x800000;
            persisted[ch].reference_code[gain] = input_code(gain, nominal_uv[gain]);
            persisted[ch].reference_uv[gain] = nominal_uv[gain];
            persisted[ch].az_code[gain] = 0x800099;
            assert(dvm_cal_store_point(&persisted[ch], gain,
                       input_code(gain, nominal_uv[gain] / 3),
                       nominal_uv[gain] / 3)
                == gain);
        }
    }
}

static void watch_active(const struct dvm_calibration* cal)
{
    save_watch = cal;
    memcpy(before_save, cal->active, sizeof(before_save));
}

static void assert_old_active(const struct dvm_calibration* cal)
{
    assert(memcmp(&cal->active, &before_save, sizeof(before_save)) == 0);
}

static void assert_snapshot(const struct dvm_calibration* cal,
    const struct dvm_cal_store* expected)
{
    for (uint8_t ch = 0; ch < 2; ch++) {
        for (uint8_t gain = 0; gain < 3; gain++) {
            uint8_t body[DVM_CAL_SNAPSHOT_SIZE];
            bool valid = (expected[ch].valid_gains & (1u << gain)) != 0;
            bool zero = valid || expected[ch].zero_ready;
            uint8_t want[DVM_CAL_SNAPSHOT_SIZE] = { 0 };
            want[0] = zero | (valid << 1);
            if (zero)
                dvm_put_le24(want + 1, valid ? expected[ch].zero_code[gain] : expected[ch].pending_zero_code[gain]);
            if (valid) {
                dvm_put_le24(want + 4, expected[ch].reference_code[gain]);
                dvm_put_le32(want + 7, expected[ch].reference_uv[gain]);
                dvm_put_le24(want + 11, expected[ch].az_code[gain]);
            }
            assert(dvm_cal_snapshot(cal, ch, gain, body) == 0);
            assert(memcmp(body, want, sizeof(want)) == 0);
            for (uint8_t slot = 0; slot < DVM_CAL_MAX_POINTS; slot++) {
                uint8_t point[DVM_CAL_POINT_SIZE];
                uint8_t want_point[DVM_CAL_POINT_SIZE] = { 0 };
                if (expected[ch].points[slot].gain == gain && dvm_get_le32(expected[ch].points[slot].uv)) {
                    memcpy(want_point, &expected[ch].points[slot], sizeof(want_point));
                    want_point[7] = ch | (gain << 1);
                }
                assert(dvm_cal_point(cal, ch, gain, slot, point) == 0);
                assert(memcmp(point, want_point, sizeof(point)) == 0);
            }
        }
    }
}

/* The same acquisition read/next spans used by SEND, with CAL as the consumer.
 * No direct ADC reads or private calibration collector are simulated here.
 */
static void consume_fifo(struct dvm_calibration* cal,
    struct dvm_acquisition* acquisition)
{
    struct pollfd adc_poll;
    while (fifo_read < fifo_count) {
        assert(dvm_acquisition_receive(acquisition, capturing ? POLLIN : 0) == 0);
        now += MSEC2TICK(10);
        assert(dvm_acquisition_poll(acquisition, &adc_poll, false, 0) == 0);
        struct dvm_acquisition_span span;
        while (dvm_acquisition_next(acquisition, &span))
            assert(dvm_cal_consume(cal, acquisition, &span) == 0);
    }
}

static void queue_samples(uint32_t code, size_t count)
{
    assert(count <= sizeof(fifo) / sizeof(fifo[0]));
    fifo_read = 0;
    fifo_count = count;
    for (size_t i = 0; i < count; i++)
        fifo[i] = (struct adc_msg_s) { 0, code };
}

static void drain_fifo(struct dvm_calibration* cal,
    struct dvm_acquisition* acquisition)
{
    assert(!capturing);
    for (unsigned int reads = 0; !dvm_acquisition_drained(acquisition); reads++) {
        assert(reads < 4);
        assert(dvm_acquisition_receive(acquisition, 0) == 0);
        struct dvm_acquisition_span span;
        while (dvm_acquisition_next(acquisition, &span))
            assert(dvm_cal_consume(cal, acquisition, &span) == 0);
    }
}

static void assert_external_configs(uint8_t channel, uint8_t gain,
    uint8_t dac, unsigned int count)
{
    assert(calibration_config_count == count);
    for (unsigned int i = 0; i < count; i++) {
        const struct dvm_config* cfg = &calibration_configs[i];
        assert(cfg->request_mhz == 50000);
        assert(cfg->channels == (1u << (DVM_CH0 + channel)));
        assert(cfg->gain[0] == gain && cfg->gain[1] == gain);
        assert(!(cfg->flags & (DVM_CONFIG_AZ | DVM_CONFIG_PC)));
        assert(cfg->dac == dac);
    }
}

static void start_point(struct dvm_calibration* cal,
    struct dvm_acquisition* acquisition, struct dvm_config* normal,
    uint8_t channel, uint8_t gain)
{
    assert(dvm_cal_load(cal) == 0);
    watch_active(cal);
    normal_config = normal;
    external_request(cal, channel, 100000, false);
    assert(cal->request.gain == DVM_CAL_GAIN_AUTO);
    cal->request.gain = gain; /* Explicit wire selection, not automatic sensitive gain. */
    assert(dvm_cal_handler_start(cal, acquisition, normal) == 0);
    assert(cal->job.multipoint && cal->job.resolved_gain == gain);
    assert(cal->job.phase == DVM_CAL_PHASE_REFERENCE);
    assert(dvm_cal_handler_active(cal) && !cal->local);
}

static void check_multipoint_publish(void)
{
    for (uint8_t channel = 0; channel < 2; channel++) {
        for (uint8_t gain = 0; gain < 3; gain++) {
            seed_base();
            persisted[channel].zero_ready = false; /* Active base suffices without pending zero. */
            struct dvm_config normal = { .flags = DVM_CONFIG_CH0, .dac = 17 };
            struct dvm_acquisition acquisition = init_acquisition(451);
            struct dvm_calibration cal = { 0 };
            unsigned int previous = saves;
            start_point(&cal, &acquisition, &normal, channel, gain);
            uint32_t code = input_code(gain, 100000);
            for (unsigned int phase = 0; phase < 2; phase++) {
                queue_samples(code, STEP_SAMPLES);
                consume_fifo(&cal, &acquisition);
                assert(!capturing);
                assert(saves == previous);
                assert_old_active(&cal);
                assert_snapshot(&cal, before_save);
                assert(cal.progress == (phase ? DVM_CAL_READY_TO_SAVE : DVM_CAL_NEXT_STEP));
                if (phase) {
                    assert(dvm_get_le24(cal.job.candidate.points[3].code) == code);
                    assert(dvm_get_le32(cal.job.candidate.points[3].uv) == 100000);
                    assert(cal.job.candidate.points[3].gain == gain);
                } else {
                    assert(memcmp(&cal.job.candidate, &before_save[channel], sizeof(before_save[channel])) == 0);
                }
                assert(dvm_cal_handler_advance(&cal, &acquisition, &normal) == 0);
                assert(saves == previous); /* Ready is not enough: tail must drain. */
                drain_fifo(&cal, &acquisition);
                assert(dvm_cal_handler_advance(&cal, &acquisition, &normal) == (int)phase);
                if (!phase)
                    assert(cal.job.phase == DVM_CAL_PHASE_VERIFY && capturing);
            }
            assert_external_configs(channel, gain, normal.dac, 2);
            assert(!dvm_cal_handler_active(&cal) && !capturing);
            assert(acquisition.sequence == 451 && saves == previous + 1);
            assert(cal.job.report.reason == DVM_CAL_OK);
            assert(cal.job.report.raw_code[channel] == (int32_t)code);
            assert(memcmp(&cal.active[channel], &cal.job.candidate, sizeof(cal.job.candidate)) == 0);
            assert(memcmp(&persisted, &cal.active, sizeof(persisted)) == 0);
            struct dvm_cal_store expected[2];
            memcpy(expected, before_save, sizeof(expected));
            expected[channel].points[3] = cal.active[channel].points[3];
            assert(memcmp(&cal.active, &expected, sizeof(expected)) == 0);
            struct dvm_calibration reloaded = { 0 };
            assert(dvm_cal_load(&reloaded) == 0);
            assert_snapshot(&reloaded, expected);
        }
    }
}

enum point_fault {
    POINT_MISSING,
    POINT_GAP,
    POINT_INVALID,
    POINT_TAIL_LOW,
    POINT_TAIL_HIGH,
    POINT_TAIL_CHANNEL,
    POINT_DRAIN_INVALID,
};

static void check_multipoint_failures(void)
{
    for (unsigned int phase = 0; phase < 2; phase++) {
        for (unsigned int fault = POINT_MISSING; fault <= POINT_DRAIN_INVALID; fault++) {
            seed_base();
            struct dvm_config normal = { .flags = DVM_CONFIG_CH0, .dac = 19 };
            struct dvm_acquisition acquisition = init_acquisition(777);
            struct dvm_calibration cal = { 0 };
            unsigned int previous = saves;
            start_point(&cal, &acquisition, &normal, 1, 0);
            uint32_t code = input_code(0, 100000);
            if (phase) {
                queue_samples(code, STEP_SAMPLES);
                consume_fifo(&cal, &acquisition);
                drain_fifo(&cal, &acquisition);
                assert(dvm_cal_handler_advance(&cal, &acquisition, &normal) == 0);
                assert(cal.job.phase == DVM_CAL_PHASE_VERIFY);
            }
            size_t count = STEP_SAMPLES;
            if (fault == POINT_MISSING)
                count--;
            else if (fault >= POINT_TAIL_LOW && fault <= POINT_TAIL_CHANNEL)
                count++;
            queue_samples(code, count);
            if (fault == POINT_INVALID)
                fifo[STEP_SAMPLES - 1].am_data = -1;
            if (fault == POINT_TAIL_LOW)
                fifo[STEP_SAMPLES].am_data = 0;
            if (fault == POINT_TAIL_HIGH)
                fifo[STEP_SAMPLES].am_data = 0xffffff;
            if (fault == POINT_TAIL_CHANNEL)
                fifo[STEP_SAMPLES].am_channel = 1;
            consume_fifo(&cal, &acquisition);
            if (fault == POINT_MISSING) {
                assert(capturing && cal.job.stats.count == STEP_SAMPLES - 1);
                now += MSEC2TICK(3000);
                assert(dvm_cal_handler_advance(&cal, &acquisition, &normal) == 0);
            } else if (fault == POINT_DRAIN_INVALID) {
                assert(!capturing);
                queue_samples(code, 1);
                fifo[0].am_data = -1;
            } else if (fault == POINT_GAP) {
                tail = -EIO; /* Unknown FIFO losses after the completed phase. */
            }
            drain_fifo(&cal, &acquisition);
            assert(dvm_cal_handler_advance(&cal, &acquisition, &normal) == 1);
            assert(cal.job.report.reason == DVM_CAL_ADC_ERROR);
            assert(!dvm_cal_handler_active(&cal) && !capturing);
            assert(acquisition.sequence == 777 && saves == previous);
            assert_old_active(&cal);
            assert_snapshot(&cal, before_save);
            assert(memcmp(&persisted, &before_save, sizeof(persisted)) == 0);
            assert_external_configs(1, 0, normal.dac, phase + 1);
        }
    }
}

static void check_multipoint_save_reload(void)
{
    for (unsigned int outcome = 0; outcome < 3; outcome++) {
        seed_base();
        struct dvm_config normal = { .flags = DVM_CONFIG_CH0, .dac = 23 };
        struct dvm_acquisition acquisition = init_acquisition(812);
        struct dvm_calibration cal = { 0 };
        unsigned int previous = saves;
        start_point(&cal, &acquisition, &normal, 0, 1);
        for (unsigned int phase = 0; phase < 2; phase++) {
            queue_samples(input_code(1, 100000), STEP_SAMPLES);
            consume_fifo(&cal, &acquisition);
            drain_fifo(&cal, &acquisition);
            if (phase) {
                save_error = true;
                publish_on_error = outcome == 1;
                load_error = outcome == 2;
            }
            assert(dvm_cal_handler_advance(&cal, &acquisition, &normal) == (int)phase);
        }
        assert(saves == previous + 1 && cal.job.report.reason == DVM_CAL_STORAGE_ERROR);
        assert(!capturing && !cal.running && acquisition.sequence == 812);
        assert_external_configs(0, 1, normal.dac, 2);
        if (outcome == 1)
            assert(memcmp(&cal.active, &persisted, sizeof(persisted)) == 0);
        else
            assert_old_active(&cal);
        if (outcome == 2) {
            uint8_t body[DVM_CAL_SNAPSHOT_SIZE];
            assert(!cal.storage_ready[0]);
            assert(dvm_cal_snapshot(&cal, 0, 1, body) == -EIO);
            assert(dvm_cal_point(&cal, 0, 1, 0, body) == -EIO);
        } else {
            assert(cal.storage_ready[0]);
            assert_snapshot(&cal, persisted);
        }
    }
}

static void check_clear_domains(void)
{
    for (uint8_t ch = 0; ch < 2; ch++) {
        for (unsigned int range = 0; range < 4; range++) {
            for (uint8_t inl_only = 0; inl_only < 2; inl_only++) {
                seed_base();
                struct dvm_calibration cal = { 0 };
                assert(dvm_cal_load(&cal) == 0);
                watch_active(&cal);
                struct dvm_cal_store expected[2];
                memcpy(expected, cal.active, sizeof(expected));
                uint8_t gain = range == 3 ? DVM_CAL_GAIN_AUTO : range;
                for (uint8_t g = 0; g < 3; g++) {
                    if (gain != DVM_CAL_GAIN_AUTO && gain != g)
                        continue;
                    expected[ch].points[g] = (struct dvm_cal_point) { 0 };
                    if (!inl_only) {
                        expected[ch].valid_gains &= ~(1u << g);
                        expected[ch].zero_code[g] = 0;
                        expected[ch].reference_code[g] = 0;
                        expected[ch].reference_uv[g] = 0;
                        expected[ch].az_code[g] = 0;
                    }
                }
                if (!inl_only) {
                    expected[ch].zero_ready = false;
                    memset(expected[ch].pending_zero_code, 0,
                        sizeof(expected[ch].pending_zero_code));
                }
                unsigned int previous = saves;
                assert(dvm_cal_manage(&cal, ch, gain, DVM_CAL_CLEAR, inl_only) == 0);
                assert(saves == previous + 1);
                assert(memcmp(&cal.active, &expected, sizeof(expected)) == 0);
                assert(memcmp(&persisted, &expected, sizeof(expected)) == 0);
                struct dvm_calibration reloaded = { 0 };
                assert(dvm_cal_load(&reloaded) == 0);
                assert_snapshot(&reloaded, expected);
            }
        }
    }
}

static void check_manage_reload_errors(void)
{
    for (unsigned int operation = 0; operation < 2; operation++) {
        for (unsigned int outcome = 0; outcome < 3; outcome++) {
            seed_base();
            struct dvm_calibration cal = { 0 };
            assert(dvm_cal_load(&cal) == 0);
            watch_active(&cal);
            unsigned int previous = saves;
            unsigned int previous_loads = loads;
            save_error = true;
            publish_on_error = outcome == 1;
            load_error = outcome == 2;
            assert(dvm_cal_manage(&cal, 1, 2,
                       operation ? DVM_CAL_DELETE : DVM_CAL_CLEAR,
                       operation ? 2 : 1)
                == -EIO);
            assert(saves == previous + 1 && loads == previous_loads + 1);
            if (outcome == 1) {
                struct dvm_cal_store expected[2];
                memcpy(expected, before_save, sizeof(expected));
                expected[1].points[2] = (struct dvm_cal_point) { 0 };
                assert(memcmp(&cal.active, &expected, sizeof(expected)) == 0);
            } else {
                assert_old_active(&cal);
            }
            if (outcome == 2) {
                uint8_t body[DVM_CAL_SNAPSHOT_SIZE];
                assert(!cal.storage_ready[1]);
                assert(dvm_cal_snapshot(&cal, 1, 2, body) == -EIO);
                assert(dvm_cal_point(&cal, 1, 2, 5, body) == -EIO);
                previous = saves;
                assert(dvm_cal_manage(&cal, 1, 2, DVM_CAL_CLEAR, 1) == -EIO);
                assert(saves == previous);
            } else {
                assert(cal.storage_ready[1]);
                assert_snapshot(&cal, persisted);
            }
            save_error = load_error = publish_on_error = false;
            assert(dvm_cal_load(&cal) == 0);
            assert_snapshot(&cal, persisted);
        }
    }
}

static void check_manage_rejections(void)
{
    seed_base();
    struct dvm_calibration cal = { 0 };
    assert(dvm_cal_load(&cal) == 0);
    watch_active(&cal);
    unsigned int previous = saves;
    assert(dvm_cal_manage(&cal, 2, 0, DVM_CAL_CLEAR, 1) == -EINVAL);
    assert(dvm_cal_manage(&cal, 0, 3, DVM_CAL_CLEAR, 1) == -EINVAL);
    assert(dvm_cal_manage(&cal, 0, 0, 0, 0) == -EINVAL);
    assert(dvm_cal_manage(&cal, 0, 0, DVM_CAL_CLEAR, 2) == -EINVAL);
    assert(dvm_cal_manage(&cal, 1, 0, DVM_CAL_DELETE, 7) < 0);
    assert(dvm_cal_manage(&cal, 0, 0, DVM_CAL_DELETE, 7) == -ENOENT);
    assert(saves == previous);
    assert_old_active(&cal);
    uint8_t body[DVM_CAL_POINT_SIZE];
    assert(dvm_cal_point(&cal, 2, 0, 0, body) == -EINVAL);
    assert(dvm_cal_point(&cal, 0, 3, 0, body) == -EINVAL);
    assert(dvm_cal_point(&cal, 0, 0, DVM_CAL_MAX_POINTS, body) == -EINVAL);
    unavailable_channel = 1;
    assert(dvm_cal_load(&cal) == -EIO && cal.storage_ready[0] && !cal.storage_ready[1]);
    assert(dvm_cal_point(&cal, 0, 0, 0, body) == 0);
    assert(dvm_cal_point(&cal, 1, 0, 0, body) == -EIO);
    assert(dvm_cal_manage(&cal, 0, 0, DVM_CAL_CLEAR, 1) == 0);
    assert(dvm_cal_manage(&cal, 1, 0, DVM_CAL_CLEAR, 1) == -EIO);
    assert(saves == previous + 1);
    previous = saves;
    watch_active(&cal);
    load_error = true;
    assert(dvm_cal_load(&cal) == -EIO && !cal.storage_ready[0]);
    assert_old_active(&cal);
    struct dvm_config normal = { .flags = DVM_CONFIG_CH0 };
    struct dvm_acquisition acquisition = init_acquisition(0);
    external_request(&cal, 0, 100000, false);
    cal.request.gain = 0;
    assert(dvm_cal_handler_start(&cal, &acquisition, &normal) == 1);
    assert(cal.job.report.reason == DVM_CAL_STORAGE_ERROR && !capturing);
    assert(saves == previous);
}

static struct dvm_self_table self_persisted[2][2];
static unsigned int self_saves;
static int self_save_error;
static int self_load_error[2];
static unsigned int self_loads[2];

static void check_self_timeout(bool high)
{
    seed_base();
    struct dvm_calibration cal = { 0 };
    struct dvm_config normal = { .request_mhz = 5000, .channels = 1 };
    struct dvm_acquisition acquisition = init_acquisition(19);
    unsigned int previous = self_saves;
    assert(dvm_cal_load(&cal) == 0);
    self_request(&cal, 0, false);
    assert(dvm_cal_handler_start(&cal, &acquisition, &normal) == 0);
    if (high) {
        struct adc_msg_s sample = { .am_data = 0x800000 };
        struct dvm_acquisition_span span = { .records = &sample, .count = 1 };
        for (unsigned int i = 0; i < DVM_SELF_LOW_SAMPLES + 5; i++)
            assert(dvm_cal_consume(&cal, &acquisition, &span) == 0);
        assert(!capturing);
        drain_fifo(&cal, &acquisition);
        assert(dvm_cal_handler_advance(&cal, &acquisition, &normal) == 0);
        assert(cal.self_job.stage == DVM_SELF_HIGH);
    }

    /* 100 ms discard + 2 s margin + either 1281 or 163 ms of samples. */
    unsigned int timeout = high ? 2263 : 3381;
    now += MSEC2TICK(timeout) - 1;
    assert(dvm_cal_handler_advance(&cal, &acquisition, &normal) == 0 && capturing);
    now++;
    assert(dvm_cal_handler_advance(&cal, &acquisition, &normal) == 0 && !capturing);
    assert(!capturing);
    drain_fifo(&cal, &acquisition);
    assert(dvm_cal_handler_advance(&cal, &acquisition, &normal) == 1);
    assert(!cal.running && cal.self_report.reason == DVM_CAL_ADC_ERROR);
    assert(self_saves == previous && acquisition.sequence == 19);
}

static void check_self_handler(bool bad_tail, bool storage_failure,
    bool reload_failure)
{
    seed_base();
    struct dvm_calibration cal = { 0 };
    assert(dvm_cal_load(&cal) == 0);
    if (reload_failure) {
        for (uint8_t ch = 0; ch < 2; ch++) {
            struct dvm_self_table* table = &self_persisted[ch][0];
            table->rate_mhz = 12500000;
            table->fingerprint = dvm_self_fingerprint(&cal.active[ch], ch);
            for (unsigned int i = 0; i < DVM_SELF_POINTS; i++) {
                table->point[i].high = (0x800000u + 10000u * i) * 256u;
                table->point[i].low = table->point[i].high;
            }
            assert(dvm_self_table_valid(table));
        }
        assert(dvm_cal_self_select(&cal, 12500000) == 0);
        assert(cal.self_valid[0] && cal.self_valid[1]);
    }
    struct dvm_cal_store old[2];
    memcpy(old, cal.active, sizeof(old));
    const struct dvm_self_table old_self = cal.self[0];
    struct dvm_config normal = { .request_mhz = 12500000, .channels = 1 };
    struct dvm_acquisition acquisition = init_acquisition(77);
    self_save_error = storage_failure ? (reload_failure ? -ENOMEM : -EIO) : 0;
    unsigned int previous = self_saves;
    self_steps_logged = 0;
    self_save_logged = self_saturation_logged = self_save_failure_logged = false;
    watch_self_log = true;
    self_request(&cal, 0, true);
    assert(dvm_cal_handler_start(&cal, &acquisition, &normal) == 0);
    struct adc_msg_s rows[64];
    unsigned int stages = 0;
    while (cal.running) {
        uint32_t raw = 0x800000 + 10000 * cal.self_job.point;
        if (cal.self_job.stage == DVM_SELF_HIGH)
            raw += 10;
        for (unsigned int i = 0; i < 64; i++)
            rows[i] = (struct adc_msg_s) { 0, raw };
        struct dvm_acquisition_span span = { .records = rows, .count = 64 };
        while (!!capturing)
            assert(dvm_cal_consume(&cal, &acquisition, &span) == 0);
        assert(!capturing);
        stages++;
        if (bad_tail && stages == 30)
            queue_samples(0xffffff, 1);
        drain_fifo(&cal, &acquisition);
        if (reload_failure && stages == 30)
            self_load_error[0] = -ENOMEM;
        assert(dvm_cal_handler_advance(&cal, &acquisition, &normal) == (stages == 30));
        assert(stages <= 30);
    }
    assert(stages == 30 && memcmp(&old, &cal.active, sizeof(old)) == 0);
    watch_self_log = false;
    assert(self_steps_logged == 30 && self_save_logged == !bad_tail);
    assert(self_saturation_logged == bad_tail && self_save_failure_logged == storage_failure);
    assert(acquisition.sequence == 77);
    assert(self_saves == previous + !bad_tail);
    assert(cal.self_report.reason == (bad_tail ? DVM_CAL_ADC_ERROR : storage_failure ? DVM_CAL_STORAGE_ERROR
                                                                                     : DVM_CAL_OK));
    if (reload_failure) {
        assert(!cal.self_storage_ready[0] && !cal.self_valid[0]);
        assert(cal.self_storage_ready[1] && cal.self_valid[1]);
        assert(memcmp(&cal.self[0], &old_self, sizeof(old_self)) == 0);
        assert(memcmp(&self_persisted[0][0], &old_self, sizeof(old_self)) == 0);
        uint8_t body[14];
        memset(body, 0xa5, sizeof(body));
        unsigned int attempts = self_loads[0];
        unsigned int other_attempts = self_loads[1];
        unsigned int writes = self_saves;
        /* Retained RAM cannot bypass persistent I/O or record validation errors. */
        const int errors[] = { -ENOMEM, -EIO, -EBADMSG };
        for (unsigned int i = 0; i < sizeof(errors) / sizeof(errors[0]); i++) {
            self_load_error[0] = errors[i];
            assert(dvm_cal_self_snapshot(&cal, 0, 0, 255, body) == -EIO);
            assert(self_loads[0] == ++attempts);
            for (unsigned int j = 0; j < sizeof(body); j++)
                assert(body[j] == 0xa5);
            self_request(&cal, 0, false);
            assert(dvm_cal_handler_start(&cal, &acquisition, &normal) == 1);
            assert(self_loads[0] == ++attempts);
            assert(cal.self_report.reason == DVM_CAL_STORAGE_ERROR && !capturing);
            assert(dvm_cal_self_clear(&cal, 0, 0) == -EIO);
            assert(self_loads[0] == attempts);
            assert(!cal.self_storage_ready[0] && !cal.self_valid[0]);
            assert(cal.self_valid[1] && self_loads[1] == other_attempts);
            assert(self_saves == writes);
        }
        self_load_error[0] = 0;
        assert(dvm_cal_self_snapshot(&cal, 0, 0, 255, body) == 0);
        assert(self_loads[0] == ++attempts);
        assert(cal.self_storage_ready[0] && cal.self_valid[0]);
        assert(body[8] == 1 && body[9] == DVM_SELF_POINTS);
        assert(memcmp(&cal.self[0], &old_self, sizeof(old_self)) == 0);
        assert(dvm_cal_self_snapshot(&cal, 0, 0, 0, body) == 0);
        assert(self_loads[0] == attempts); /* Ready reads need no extra load. */
        assert(dvm_get_le32(body) == old_self.point[0].high);
        /* A successful reload does not override a changed external fingerprint. */
        cal.self_storage_ready[0] = false;
        cal.active[0].reference_uv[0]++;
        assert(dvm_cal_self_snapshot(&cal, 0, 0, 255, body) == 0);
        assert(cal.self_storage_ready[0] && !cal.self_valid[0] && body[8] == 0);
        assert(body[9] == DVM_SELF_POINTS);
        memcpy(cal.active, old, sizeof(old));
        cal.self_storage_ready[0] = false;
        dvm_cal_self_refresh(&cal);
        self_request(&cal, 0, false);
        assert(dvm_cal_handler_start(&cal, &acquisition, &normal) == 0);
        assert(cal.self_storage_ready[0] && cal.self_valid[0] && capturing);
        assert(dvm_cal_handler_abort(&cal, &acquisition, &normal) == 1);
        assert(self_saves == writes && !capturing);
        cal.self_storage_ready[0] = false;
        dvm_cal_self_refresh(&cal);
        self_save_error = false;
        assert(dvm_cal_self_clear(&cal, 0, 0) == 0);
        assert(cal.self_storage_ready[0] && !cal.self_valid[0]);
        assert(cal.self[0].rate_mhz == 0 && self_saves == writes + 1);
        assert(cal.self_valid[1] && self_loads[1] == other_attempts + 1);
        assert(memcmp(&old, &cal.active, sizeof(old)) == 0);
    }
    if (!bad_tail && !storage_failure) {
        assert(cal.self_valid[0]);
        uint8_t body[14];
        assert(dvm_cal_self_snapshot(&cal, 0, 0, 255, body) == 0);
        assert(body[8] == 1 && body[9] == 10);
        cal.active[0].reference_uv[0]++;
        dvm_cal_self_refresh(&cal);
        assert(!cal.self_valid[0]);
        assert(dvm_cal_self_clear(&cal, 0, 0) == 0);
        assert(!cal.self[0].rate_mhz && !cal.self_valid[0]);
        self_request(&cal, 1, false);
        cal.active[1].valid_gains = 0;
        assert(dvm_cal_handler_start(&cal, &acquisition, &normal) == 1);
        assert(cal.self_report.reason == DVM_CAL_ZERO_REQUIRED && !capturing);
    }
    self_save_error = false;
}

static void check_exact_self_selection(void)
{
    seed_base();
    struct dvm_calibration cal = { 0 };
    assert(dvm_cal_load(&cal) == 0);
    memset(self_persisted, 0, sizeof(self_persisted));
    static const uint32_t rates[] = { 12500000, 10000000 };
    for (unsigned int ch = 0; ch < 2; ch++)
        for (unsigned int i = 0; i < 2; i++) {
            struct dvm_self_table* t = &self_persisted[ch][i];
            t->rate_mhz = rates[i];
            t->fingerprint = dvm_self_fingerprint(&cal.active[ch], ch);
        }
    uint8_t body[14];
    assert(dvm_cal_self_select(&cal, rates[0]) == 0);
    assert(cal.self_valid[0] && cal.self_valid[1]);
    assert(dvm_cal_self_snapshot(&cal, 0, rates[1], 255, body) == 0);
    assert(dvm_get_le32(body) == rates[1] && body[8]);
    assert(cal.self[0].rate_mhz == rates[0]);
    assert(dvm_cal_self_clear(&cal, 0, 5000000) == -EINVAL);
    assert(cal.self_valid[0] && cal.self[0].rate_mhz == rates[0]);
    assert(dvm_cal_self_clear(&cal, 0, rates[1]) == 0);
    assert(cal.self_valid[0] && cal.self_valid[1]);
    assert(dvm_cal_self_select(&cal, rates[1]) == 0);
    assert(!cal.self_valid[0] && cal.self_valid[1]);
    self_load_error[1] = -EIO;
    assert(dvm_cal_self_select(&cal, rates[0]) == -EIO);
    assert(cal.self_valid[0] && !cal.self_valid[1]);
    assert(dvm_cal_self_clear(&cal, 0, 0) == 0);
    assert(!cal.self_valid[0] && !cal.self[0].rate_mhz);
    self_load_error[1] = 0;
    assert(dvm_cal_self_select(&cal, rates[0]) == 0);
    assert(!cal.self_valid[0] && cal.self_valid[1]);

    /* Both rates share one bank. A failed clear at another rate must not
     * leave a cached correction active when the bank no longer validates.
     */
    assert(dvm_cal_self_select(&cal, rates[1]) == 0);
    unsigned int other_loads = self_loads[0];
    self_load_error[1] = -EBADMSG;
    assert(dvm_cal_self_clear(&cal, 1, rates[0]) == -EIO);
    assert(!cal.self_storage_ready[1] && !cal.self_valid[1]);
    assert(self_loads[0] == other_loads);
    assert(dvm_cal_self_snapshot(&cal, 1, 0, UINT8_MAX, body) == -EIO);
    self_load_error[1] = 0;
    assert(dvm_cal_self_snapshot(&cal, 1, 0, UINT8_MAX, body) == 0);
    assert(dvm_get_le32(body) == rates[1] && cal.self_valid[1]);
}

int main(void)
{
    check_snapshot();
    check_point_management();
    check_bad_span(false, false);
    check_bad_span(true, false);
    check_bad_span(true, true);
    check_same_span_tail();
    check_timeout();
    run_zero(false);
    run_zero(true);
    run_gain(false);
    run_gain(true);
    check_multipoint_publish();
    check_multipoint_failures();
    check_multipoint_save_reload();
    check_clear_domains();
    check_manage_reload_errors();
    check_manage_rejections();
    check_self_timeout(false);
    check_self_timeout(true);
    check_self_handler(false, false, false);
    check_self_handler(true, false, false);
    check_self_handler(false, true, false);
    check_self_handler(false, true, true);
    check_exact_self_selection();
    puts("cal_handler: legacy, multipoint spans, publication and management passed");
    return 0;
}

/* Persistence has its own fault-injection test. No file I/O in handler tests. */
static int stored_rate(uint32_t rate)
{
    return rate == 12500000 ? 0 : rate == 10000000 ? 1
                                                   : -1;
}

int dvm_self_store_load(struct dvm_self_table* table, uint8_t channel,
    uint32_t rate)
{
    self_loads[channel]++;
    if (self_load_error[channel])
        return self_load_error[channel];
    int index = stored_rate(rate);
    if (index < 0)
        memset(table, 0, sizeof(*table));
    else
        memcpy(table, &self_persisted[channel][index], sizeof(*table));
    return 0;
}

int dvm_self_store_save(const struct dvm_self_table* table, uint8_t channel)
{
    self_saves++;
    if (self_save_error)
        return self_save_error;
    int index = stored_rate(table->rate_mhz);
    assert(index >= 0);
    memcpy(&self_persisted[channel][index], table, sizeof(*table));
    return 0;
}

int dvm_self_store_clear(uint8_t channel, uint32_t rate)
{
    int index = stored_rate(rate);
    if (rate && index < 0)
        return -EINVAL;
    if (self_load_error[channel])
        return -EIO;
    self_saves++;
    if (rate)
        memset(&self_persisted[channel][index], 0, sizeof(struct dvm_self_table));
    else
        memset(self_persisted[channel], 0, sizeof(self_persisted[channel]));
    return 0;
}
