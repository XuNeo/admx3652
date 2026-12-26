#include "cal/calibration.h"

#include "acquisition.h"
#include "adc.h"
#include "cal/local.h"
#include "cal/self_store.h"
#include "cal/voltage.h"
#include "config.h"
#include "rate.h"

#include <assert.h>
#include <errno.h>
#include <nuttx/clock.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define RATE 12000000u
#define OTHER_RATE 59920u
#define MID 0x800000u
#define SPAN 1000000u
#define REF_UV 2000000u

enum owner { FREE,
    UART,
    LOCAL };

static enum owner owner;
static struct dvm_cal_request local_request;
static struct dvm_cal_report local_report;
static struct dvm_cal_store persisted[2];
static struct dvm_self_table tables[2][2];
static struct dvm_config config;
static struct dvm_calibration cal;
static struct dvm_acquisition acquisition;
struct dvm_adc_s {
    uint8_t unused;
};

static dvm_adc_t mock_adc;
static clock_t now;
static uint8_t response[DVM_CAL_SNAPSHOT_SIZE + 1];
static uint8_t size;
static bool capturing;
static uint32_t sample_code;
static uint8_t samples_pending;
static unsigned int starts, stops, ext_saves, self_saves, self_loads;
static unsigned int reserves, completions, replies, warnings;
static int local_result, stop_error, save_error, select_error, tail_error;

void test_cal_log(const char* format, ...)
{
    char message[128];
    va_list ap;
    va_start(ap, format);
    vsnprintf(message, sizeof(message), format, ap);
    va_end(ap);
    assert(strstr(message, "[cal] ") == message);
    warnings++;
}

clock_t clock_systime_ticks(void)
{
    return now;
}

bool dvm_cal_reserve_uart(void)
{
    reserves++;
    if (owner != FREE)
        return false;
    owner = UART;
    return true;
}

bool dvm_cal_local_request(struct dvm_cal_request* req)
{
    if (owner != LOCAL)
        return false;
    *req = local_request;
    return true;
}

void dvm_cal_local_reply(int result, const void* body, uint8_t len)
{
    assert(owner == LOCAL);
    assert((result == 0 || !len) && len <= DVM_CAL_SNAPSHOT_SIZE);
    if (len)
        memcpy(response, body, len);
    size = len;
    local_result = result;
    replies++;
    owner = FREE;
}

void dvm_cal_complete(const struct dvm_cal_report* report)
{
    assert(owner != FREE);
    if (owner == LOCAL) {
        assert(report);
        local_report = *report;
    }
    completions++;
    owner = FREE;
}

int __wrap_dvm_cal_store_load(struct dvm_cal_store* store, uint8_t channel)
{
    *store = persisted[channel];
    return 0;
}

int __wrap_dvm_cal_store_save(const struct dvm_cal_store* store, uint8_t channel)
{
    assert(!capturing);
    ext_saves++;
    if (!save_error)
        persisted[channel] = *store;
    return save_error;
}

int dvm_self_store_load(struct dvm_self_table* table, uint8_t channel, uint32_t rate)
{
    assert(channel < 2);
    self_loads++;
    if (channel == 0 && select_error)
        return select_error;
    *table = (struct dvm_self_table) { 0 };
    if (rate == RATE || rate == OTHER_RATE)
        *table = tables[channel][rate == OTHER_RATE];
    return 0;
}

int dvm_self_store_save(const struct dvm_self_table* table, uint8_t channel)
{
    assert(channel < 2 && table->rate_mhz == RATE && !capturing);
    assert(dvm_self_table_valid(table));
    self_saves++;
    tables[channel][0] = *table;
    return 0;
}

int dvm_self_store_clear(uint8_t channel, uint32_t rate)
{
    assert(channel < 2 && !capturing);
    if (rate && rate != RATE && rate != OTHER_RATE)
        return -EINVAL;
    if (!rate || rate == RATE)
        tables[channel][0] = (struct dvm_self_table) { 0 };
    if (!rate || rate == OTHER_RATE)
        tables[channel][1] = (struct dvm_self_table) { 0 };
    return 0;
}

int __wrap_dvm_reconfigure(dvm_adc_t* dev, struct dvm_config* cfg,
    const struct dvm_config* previous)
{
    assert(dev == &mock_adc && !capturing && !previous);
    cfg->count = 1;
    cfg->rate_mhz = cfg->request_mhz == DVM_SELF_LOW_RATE_MHZ
        ? DVM_SELF_LOW_ACTUAL_MHZ
        : cfg->request_mhz;
    return 0;
}

int dvm_adc_fd(const dvm_adc_t* adc)
{
    assert(adc == &mock_adc && capturing);
    return 17;
}

int dvm_adc_start(dvm_adc_t* adc, dvm_adc_early_cb_t early)
{
    assert(adc == &mock_adc && !early && !capturing);
    starts++;
    capturing = true;
    return 0;
}

int dvm_adc_stop(dvm_adc_t* adc)
{
    assert(adc == &mock_adc);
    if (!capturing)
        return 0; /* adc_stop does not issue a second standby ioctl. */
    if (stop_error)
        return stop_error;
    stops++;
    capturing = false;
    return 0;
}

ssize_t dvm_adc_read(dvm_adc_t* adc, void* buf, size_t len)
{
    assert(adc == &mock_adc && buf && len);
    if (!capturing) {
        assert(!samples_pending);
        return tail_error ? tail_error : -EAGAIN;
    }
    struct adc_msg_s* rows = buf;
    uint8_t count = samples_pending;
    assert(count && sizeof(*rows) * count <= len);
    for (uint8_t i = 0; i < count; i++)
        rows[i] = (struct adc_msg_s) { 0, (int32_t)sample_code };
    samples_pending = 0;
    return sizeof(*rows) * count;
}

static void reset(void)
{
    assert(!capturing && !samples_pending && owner == FREE);
    cal = (struct dvm_calibration) { 0 };
    acquisition = (struct dvm_acquisition) { .adc = &mock_adc, .sequence = 42 };
    config = (struct dvm_config) { .request_mhz = RATE, .rate_mhz = RATE, .channels = (1u << DVM_CH0) | (1u << DVM_CH1), .count = 1 };
    memset(persisted, 0, sizeof(persisted));
    memset(tables, 0, sizeof(tables));
    memset(response, 0xa5, sizeof(response));
    starts = stops = ext_saves = self_saves = self_loads = 0;
    reserves = completions = replies = warnings = 0;
    size = UINT8_MAX;
    select_error = save_error = stop_error = tail_error = 0;
    now = 3;
}

static void seed(void)
{
    for (uint8_t ch = 0; ch < 2; ch++) {
        persisted[ch].valid_gains = 1;
        persisted[ch].zero_code[0] = MID;
        persisted[ch].reference_code[0] = MID + SPAN;
        persisted[ch].reference_uv[0] = REF_UV;
        persisted[ch].az_code[0] = MID + 19 + ch;
        assert(dvm_cal_store_point(&persisted[ch], 0, MID + SPAN / 2, REF_UV / 2) == 0);
        for (uint8_t idx = 0; idx < 2; idx++) {
            struct dvm_self_table* t = &tables[ch][idx];
            t->rate_mhz = idx ? OTHER_RATE : RATE;
            t->fingerprint = dvm_self_fingerprint(&persisted[ch], ch);
            assert(t->fingerprint);
            for (uint8_t i = 0; i < DVM_SELF_POINTS; i++) {
                t->point[i].high = (MID + SPAN * i / 10) * 256u;
                t->point[i].low = t->point[i].high + (80 + ch) * 256u;
            }
            assert(dvm_self_table_valid(t));
        }
    }
    assert(dvm_cal_load(&cal) == 0);
    dvm_cal_select(&cal, RATE);
}

static int submit(uint8_t op, const uint8_t* args, uint8_t len)
{
    size = UINT8_MAX;
    int ret = dvm_cal_submit(&cal, op, args, len, response, &size);
    assert(response[DVM_CAL_SNAPSHOT_SIZE] == 0xa5);
    if (ret != 0)
        assert(size == 0);
    return ret;
}

static int step(void)
{
    return dvm_cal_step(&cal, &acquisition, &config);
}

static void finish(int expected, uint8_t len, bool local_expected, bool replay_expected)
{
    bool local, replay;
    size = UINT8_MAX;
    assert(dvm_cal_finish(&cal, response, &size, &local, &replay) == expected);
    assert(owner == FREE && size == len && local == local_expected && replay == replay_expected);
    assert(response[DVM_CAL_SNAPSHOT_SIZE] == 0xa5);
}

static void query_uart(void)
{
    reset();
    seed();
    assert(submit(DVM_CMD_GET_CALIBRATION, (uint8_t[]) { 1, 0 }, 2) == 0);
    assert(size == 14 && response[0] == 3 && dvm_get_le24(response + 1) == MID);
    assert(dvm_get_le24(response + 4) == MID + SPAN);
    assert(dvm_get_le32(response + 7) == REF_UV && dvm_get_le24(response + 11) == MID + 20);
    assert(submit(DVM_CMD_GET_CAL_POINT, (uint8_t[]) { 1, 0, 0 }, 3) == 0);
    assert(size == 8 && !memcmp(response, &persisted[1].points[0], 7) && response[7] == 1);
    assert(submit(DVM_CMD_GET_CAL_POINT, (uint8_t[]) { 0, 0, 1 }, 3) == 0);
    assert(size == 8 && !memcmp(response, (uint8_t[8]) { 0 }, 8));

    uint8_t args[6] = { 0, UINT8_MAX };
    assert(submit(DVM_CMD_GET_SELF_CAL, args, 2) == 0);
    assert(size == 14 && dvm_get_le32(response) == RATE);
    assert(dvm_get_le32(response + 4) == tables[0][0].fingerprint);
    assert(response[8] == 1 && response[9] == 10 && dvm_get_le32(response + 10) == 0);
    dvm_put_le32(args + 2, OTHER_RATE);
    assert(submit(DVM_CMD_GET_SELF_CAL, args, 6) == 0);
    assert(size == 14 && dvm_get_le32(response) == OTHER_RATE && response[8] == 1);
    args[1] = DVM_SELF_POINTS - 1;
    assert(submit(DVM_CMD_GET_SELF_CAL, args, 6) == 0);
    assert(size == 8 && dvm_get_le32(response) == tables[0][1].point[9].high);
    assert(dvm_get_le32(response + 4) == tables[0][1].point[9].low);
    for (uint8_t i = 0; i < dvm_rate_count(); i++) {
        uint32_t requested, actual;
        assert(dvm_rate_get(i, &requested, &actual) == 0);
        assert(submit(DVM_CMD_GET_SELF_RATES, &i, 1) == 0);
        assert(size == 9 && response[0] == dvm_rate_count());
        assert(dvm_get_le32(response + 1) == requested && dvm_get_le32(response + 5) == actual);
    }
    assert(reserves == 0 && owner == FREE && self_loads == 4);
}

static void malformed_and_busy(void)
{
    reset();
    static const struct {
        uint8_t op;
        unsigned int allowed;
    } shapes[] = {
        { DVM_CMD_GET_CALIBRATION, 1u << 2 },
        { DVM_CMD_GET_CAL_POINT, 1u << 3 },
        { DVM_CMD_GET_SELF_CAL, (1u << 2) | (1u << 6) },
        { DVM_CMD_GET_SELF_RATES, 1u << 1 },
        { DVM_CMD_CALIBRATE, (1u << 5) | (1u << 6) },
        { DVM_CMD_SELF_CAL, 1u << 5 },
        { DVM_CMD_CLEAR_SELF_CAL, (1u << 1) | (1u << 5) },
        { DVM_CMD_MANAGE_CAL, 1u << 4 },
        { UINT8_MAX, 0 },
    };
    for (size_t i = 0; i < sizeof(shapes) / sizeof(shapes[0]); i++) {
        for (uint8_t len = 0; len <= 7; len++) {
            if (!(shapes[i].allowed & (1u << len)))
                assert(submit(shapes[i].op, NULL, len) == -EINVAL);
        }
    }
    uint8_t args[6] = { 2 };
    assert(submit(DVM_CMD_CALIBRATE, args, 6) == -EINVAL);
    assert(submit(DVM_CMD_SELF_CAL, args, 5) == -EINVAL);
    assert(submit(DVM_CMD_CLEAR_SELF_CAL, args, 1) == -EINVAL);
    assert(submit(DVM_CMD_MANAGE_CAL, args, 4) == -EINVAL);
    assert(submit(DVM_CMD_GET_CALIBRATION, args, 2) == -EINVAL);
    assert(submit(DVM_CMD_GET_CAL_POINT, args, 3) == -EINVAL);
    assert(submit(DVM_CMD_GET_SELF_CAL, args, 6) == -EINVAL);
    args[0] = dvm_rate_count();
    assert(submit(DVM_CMD_GET_SELF_RATES, args, 1) == -EINVAL);
    assert(reserves == 0 && response[0] == 0xa5);

    owner = LOCAL;
    local_request = (struct dvm_cal_request) { .op = UINT8_MAX };
    args[0] = 1;
    assert(submit(DVM_CMD_CLEAR_SELF_CAL, args, 1) == -EBUSY && reserves == 1);
    assert(dvm_cal_take_local(&cal) == 0);
    assert(owner == FREE && local_result == -EINVAL && replies == 1 && size == 0);
    assert(dvm_cal_take_local(&cal) == 0 && replies == 1);
    assert(submit(DVM_CMD_GET_CALIBRATION, args, 2) == -EIO && reserves == 1);
}

static void management(void)
{
    reset();
    seed();
    uint8_t args[] = { 1, 0, DVM_CAL_DELETE, 0 };
    assert(submit(DVM_CMD_MANAGE_CAL, args, 4) == 1 && owner == UART && ext_saves == 0);
    assert(dvm_cal_take_local(&cal) == 0);
    assert(submit(DVM_CMD_MANAGE_CAL, args, 4) == -EBUSY && reserves == 1);
    assert(step() == 1 && ext_saves == 1 && owner == UART);
    assert(!cal.self_valid[1] && cal.self_valid[0]);
    assert(acquisition.sequence == 42);
    finish(DVM_RESULT_OK, 0, false, true);
    assert(submit(DVM_CMD_MANAGE_CAL, args, 4) == 1 && step() == 1);
    finish(DVM_RESULT_INVALID, 0, false, false); /* ENOENT */
    assert(ext_saves == 1 && completions == 2);

    owner = LOCAL;
    local_request = (struct dvm_cal_request) { .op = DVM_CMD_MANAGE_CAL,
        .gain = 0,
        .action = DVM_CAL_CLEAR };
    assert(dvm_cal_take_local(&cal) == 1 && dvm_cal_take_local(&cal) == 0);
    save_error = -EIO;
    assert(step() == 1 && ext_saves == 2);
    finish(DVM_RESULT_FAILED, 0, true, false);
    assert(local_result == -EIO && replies == 1 && cal.self_valid[0]);

    uint8_t clear[5] = { 0 };
    dvm_put_le32(clear + 1, OTHER_RATE);
    assert(submit(DVM_CMD_CLEAR_SELF_CAL, clear, 5) == 1 && step() == 1);
    finish(DVM_RESULT_OK, 0, false, true);
    assert(tables[0][1].rate_mhz == 0 && cal.self_valid[0]);
    dvm_put_le32(clear + 1, 12345);
    assert(submit(DVM_CMD_CLEAR_SELF_CAL, clear, 5) == 1 && step() == 1);
    finish(DVM_RESULT_INVALID, 0, false, false);
    assert(submit(DVM_CMD_CLEAR_SELF_CAL, clear, 1) == 1 && step() == 1);
    finish(DVM_RESULT_OK, 0, false, true);
    assert(tables[0][0].rate_mhz == 0 && !cal.self_valid[0] && tables[1][0].rate_mhz == RATE);
}

static void query_local(void)
{
    reset();
    seed();
    static const uint8_t ops[] = { DVM_CMD_GET_CALIBRATION, DVM_CMD_GET_CAL_POINT,
        DVM_CMD_GET_SELF_CAL, DVM_CMD_GET_SELF_CAL };
    static const uint8_t lengths[] = { 14, 8, 14, 8 };
    for (uint8_t i = 0; i < sizeof(ops); i++) {
        owner = LOCAL;
        local_request = (struct dvm_cal_request) { .op = ops[i],
            .channel = 1,
            .gain = 0,
            .rate_mhz = OTHER_RATE,
            .value = i == 2 ? UINT8_MAX : i == 1 ? 0
                                                 : 1 };
        assert(dvm_cal_take_local(&cal) == 0 && local_result == 0 && owner == FREE);
        assert(size == lengths[i] && replies == i + 1u);
        if (i == 0)
            assert(response[0] == 3 && dvm_get_le24(response + 11) == MID + 20);
        if (i == 1)
            assert(!memcmp(response, &persisted[1].points[0], 7) && response[7] == 1);
        if (i == 2)
            assert(dvm_get_le32(response) == OTHER_RATE && response[8] == 1);
        if (i == 3)
            assert(dvm_get_le32(response + 4) == tables[1][1].point[1].low);
    }
    assert(reserves == 0 && completions == 0);
}

static void consume(uint32_t code, uint8_t count)
{
    assert(capturing && !samples_pending);
    sample_code = code;
    samples_pending = count;
    assert(dvm_acquisition_receive(&acquisition, POLLIN) == 0);
    if (count < DVM_BATCH_RECORDS) {
        struct pollfd adc_poll;
        now += MSEC2TICK(10);
        assert(dvm_acquisition_poll(&acquisition, &adc_poll, false, -1) == 0);
    }
    struct dvm_acquisition_span span;
    assert(dvm_acquisition_next(&acquisition, &span) && span.count == count);
    assert(dvm_cal_consume(&cal, &acquisition, &span) == 0);
    assert(!dvm_acquisition_next(&acquisition, &span));
}

static void drain(void)
{
    assert(!capturing);
    assert(step() == 0);
    assert(dvm_acquisition_receive(&acquisition, 0) == 0);
    struct dvm_acquisition_span span;
    assert(!dvm_acquisition_next(&acquisition, &span));
    assert(dvm_acquisition_drained(&acquisition));
}

static void external_report(void)
{
    reset();
    seed();
    const uint8_t args[5] = { 1 }; /* External zero on all gains. */
    assert(submit(DVM_CMD_CALIBRATE, args, 5) == 1 && step() == 0);
    for (uint8_t i = 0; i < 3; i++) {
        consume(MID + i, 64);
        consume(MID + i, 16);
        drain();
        assert(step() == (i == 2));
    }
    assert(ext_saves == 1 && starts == 3 && stops == 3 && acquisition.sequence == 42);
    const struct dvm_cal_report report = cal.job.report;
    finish(DVM_RESULT_OK, 10, false, true);
    assert(response[0] == DVM_CAL_OK && response[9] == report.context);
    assert(dvm_get_le32(response + 1) == (uint32_t)report.raw_code[0]);
    assert(dvm_get_le32(response + 5) == (uint32_t)report.raw_code[1]);

    uint8_t explicit_gain[6] = { 1 };
    dvm_put_le32(explicit_gain + 1, REF_UV);
    explicit_gain[5] = 3;
    assert(submit(DVM_CMD_CALIBRATE, explicit_gain, 6) == 1 && step() == 1);
    finish(DVM_RESULT_INVALID, 10, false, true);
    assert(response[0] == DVM_CAL_INVALID_REFERENCE && ext_saves == 1);

    /* Local external failure still returns a real report to the NSH caller. */
    owner = LOCAL;
    local_request = (struct dvm_cal_request) { .op = DVM_CMD_CALIBRATE,
        .channel = 1,
        .reference_uv = DVM_CAL_MAX_UV + 1,
        .gain = DVM_CAL_GAIN_AUTO };
    assert(dvm_cal_take_local(&cal) == 1 && step() == 1);
    finish(DVM_RESULT_INVALID, 0, true, false);
    assert(local_report.reason == DVM_CAL_INVALID_REFERENCE && completions == 3);
}

static void self_report_and_abort(void)
{
    reset();
    seed();
    uint8_t args[5] = { 1 };
    assert(submit(DVM_CMD_SELF_CAL, args, 5) == 1 && step() == 1);
    finish(DVM_RESULT_INVALID, 6, false, true);
    assert(response[0] == DVM_CAL_INVALID_REFERENCE && !dvm_get_le32(response + 1));
    assert(response[5] == 1 && self_saves == 0);

    owner = LOCAL;
    local_request = (struct dvm_cal_request) { .op = DVM_CMD_SELF_CAL,
        .channel = 1,
        .rate_mhz = DVM_SELF_LOW_RATE_MHZ };
    assert(dvm_cal_take_local(&cal) == 1 && step() == 1);
    finish(DVM_RESULT_INVALID, 0, true, false);
    assert(local_report.reason == DVM_CAL_INVALID_REFERENCE && completions == 2);

    config.request_mhz = config.rate_mhz = OTHER_RATE;
    dvm_cal_select(&cal, OTHER_RATE);
    dvm_put_le32(args + 1, RATE);
    assert(submit(DVM_CMD_SELF_CAL, args, 5) == 1 && step() == 0);
    for (unsigned int stage = 0; stage < 30; stage++) {
        uint32_t code = MID + 10000u * (stage / 3) + (stage % 3 == 1 ? 10 : 0);
        for (unsigned int n = 0; capturing && n < 100; n++)
            consume(code, 64);
        drain();
        assert(step() == (stage == 29));
    }
    finish(DVM_RESULT_OK, 6, false, true);
    assert(response[0] == DVM_CAL_OK && dvm_get_le32(response + 1) == RATE && response[5] == 1);
    assert(config.rate_mhz == OTHER_RATE && cal.selected_rate == OTHER_RATE && self_saves == 1);
    assert(starts == 30 && stops == 30 && acquisition.sequence == 42);

    assert(dvm_cal_abort(&cal, &acquisition, &config, -EIO) == -EIO);
    assert(submit(DVM_CMD_SELF_CAL, args, 5) == 1 && step() == 0);
    unsigned int prior_warnings = warnings;
    stop_error = -EACCES;
    assert(dvm_cal_abort(&cal, &acquisition, &config, -EIO) == -EACCES);
    assert(capturing && owner == UART && warnings == prior_warnings + 1);
    stop_error = 0;
    assert(dvm_cal_abort(&cal, &acquisition, &config, -EIO) == 1);
    finish(DVM_RESULT_FAILED, 6, false, true);
    assert(response[0] == DVM_CAL_ADC_ERROR && !dvm_get_le32(response + 1));
    assert(response[5] == 1 && self_saves == 1 && !capturing);

    /* A fatal ADC read while draining must still restore normal configuration. */
    assert(submit(DVM_CMD_SELF_CAL, args, 5) == 1 && step() == 0);
    for (unsigned int n = 0; capturing && n < 100; n++)
        consume(MID, 64);
    assert(!capturing && !dvm_acquisition_drained(&acquisition));
    unsigned int prior_stops = stops;
    tail_error = -EPROTO;
    int error = dvm_acquisition_receive(&acquisition, 0);
    assert(error == -EPROTO);
    assert(dvm_cal_abort(&cal, &acquisition, &config, error) == 1);
    tail_error = 0;
    finish(DVM_RESULT_FAILED, 6, false, true);
    assert(response[0] == DVM_CAL_ADC_ERROR && stops == prior_stops && self_saves == 1);
    assert(config.rate_mhz == OTHER_RATE && acquisition.sequence == 42);
}

static void timeout_stage(uint32_t timeout_ms)
{
    clock_t ticks = MSEC2TICK(timeout_ms);
    assert(dvm_cal_timeout(&cal, -1) == (int)TICK2MSEC(ticks));
    assert(dvm_cal_timeout(&cal, 100) == 100);
    assert(dvm_cal_timeout(&cal, 0) == 0);
    now += ticks - 1;
    assert(dvm_cal_timeout(&cal, 100) == 10 && step() == 0 && capturing);
    now++;
    assert(dvm_cal_timeout(&cal, -1) == 0);
    assert(step() == 0 && !capturing);
    assert(dvm_cal_timeout(&cal, 100) == 100 && dvm_cal_timeout(&cal, -1) == -1);
    drain();
    assert(step() == 1);
}

static void deadlines(void)
{
    reset();
    seed();
    assert(dvm_cal_timeout(&cal, 250) == 250 && dvm_cal_timeout(&cal, -1) == -1);
    uint8_t args[6] = { 0 };
    assert(submit(DVM_CMD_CALIBRATE, args, 6) == 1);
    assert(dvm_cal_timeout(&cal, 250) == 250);
    now = UINT32_MAX - 2;
    assert(step() == 0);
    timeout_stage(3000); /* Capture starts just before tick wrap. */
    finish(DVM_RESULT_FAILED, 10, false, true);
    assert(response[0] == DVM_CAL_ADC_ERROR && ext_saves == 0);

    dvm_put_le32(args + 1, RATE);
    for (uint8_t stage = 0; stage < 3; stage++) {
        assert(submit(DVM_CMD_SELF_CAL, args, 5) == 1 && step() == 0);
        for (uint8_t next = 0; next < stage; next++) {
            while (capturing)
                consume(MID + (next == 1), 64);
            drain();
            assert(step() == 0 && capturing);
        }
        uint32_t collection = stage == 1 ? 2048u * 1000000u / RATE
                                         : 64u * 1000000u / 49960u;
        timeout_stage(100 + collection + 2000);
        finish(DVM_RESULT_FAILED, 6, false, true);
        assert(response[0] == DVM_CAL_ADC_ERROR && self_saves == 0);
    }
}

static void correction(void)
{
    reset();
    seed();
    unsigned int old_loads = self_loads;
    for (uint8_t ch = 0; ch < DVM_CHANNEL_COUNT; ch++) {
        uint32_t expected = (ch < DVM_REF0 || ch >= DVM_DAC0) ? MID + 80 + (ch & 1) : MID;
        assert(dvm_cal_correct(&cal, &config, ch, MID) == expected);
    }
    assert(dvm_cal_baseline(&cal, &config, 1) == MID + 20);
    config.channels &= ~(1u << DVM_CH1);
    assert(dvm_cal_baseline(&cal, &config, 1) == MID);
    config.gain[0] = 2;
    assert(dvm_cal_correct(&cal, &config, DVM_CH0, MID) == MID);
    assert(dvm_cal_baseline(&cal, &config, 0) == MID);
    cal.active[0].zero_ready = true;
    cal.active[0].pending_zero_code[2] = MID + 105;
    assert(dvm_cal_correct(&cal, &config, DVM_CH0, MID) == MID + 80);
    assert(dvm_cal_baseline(&cal, &config, 0) == MID + 105);
    config.rate_mhz = OTHER_RATE;
    assert(dvm_cal_correct(&cal, &config, DVM_CH0, MID) == MID);
    assert(self_loads == old_loads);
    config.rate_mhz = RATE;
    select_error = -EIO;
    dvm_cal_select(&cal, RATE);
    assert(warnings == 1 && !cal.self_valid[0] && cal.self_valid[1]);
    assert(dvm_cal_correct(&cal, &config, DVM_CH0, MID) == MID);
    assert(dvm_cal_correct(&cal, &config, DVM_CH1, MID) == MID + 81);

    struct dvm_voltage_segment segment = { 0 };
    assert(dvm_cal_voltage(&cal, 1, 0, MID + SPAN / 2, &segment) == 67108864); /* 1 V */
    assert(segment.high_code > segment.low_code);
    assert(dvm_cal_voltage(&cal, 1, 0, MID - SPAN, NULL) == -134217728); /* -2 V */
    assert(dvm_cal_voltage(&cal, 1, 3, MID, NULL) == 0);
    assert(self_loads == old_loads + 2);
}

int main(void)
{
    query_uart();
    malformed_and_busy();
    management();
    query_local();
    external_report();
    self_report_and_abort();
    deadlines();
    correction();
    puts("calibration: 8 scenarios passed");
    return 0;
}
