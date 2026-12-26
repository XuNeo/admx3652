#include "cal/voltage.h"
#include "frontend.h"
/* Real measurement -> cal correction -> self/voltage, plus real service
 * config/response/TX boundaries. Include dvm.c for its static endpoints, not
 * to reproduce its event loop. Algorithm wrappers observe and forward calls;
 * calibration command wrappers abort (covered by test_calibration instead).
 */

#include <assert.h>
#include <limits.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef NDEBUG
#error "DATA integration tests require assertions"
#endif

#include "../src/device/dvm.c"
#include "cal/tables.h"

#define ADC_MID_CODE 0x800000
#define ADC_FULL_CODE 0xffffff
#define ADC_RANGE_ERROR (1u << 30)

_Static_assert(DVM_COMMAND_MAX == 27, "current command ABI");
_Static_assert(DVM_RESPONSE_MAX == 16, "current response ABI");
_Static_assert(DVM_RECORD_SIZE == 5, "unchanged DATA record ABI");
_Static_assert(sizeof(struct adc_msg_s) == DVM_RECORD_SIZE, "packed ADC ABI");
_Static_assert(DVM_DATA_HEADER_SIZE == 4, "unchanged DATA header ABI");
_Static_assert(DVM_CONFIG_RAW == 0x80, "RAW is config bit 7");

struct call {
    char kind;
    const void* table;
    uint32_t code;
    uint32_t rate;
    uint32_t result;
    uint8_t channel;
    uint8_t gain;
};

static struct call calls[DVM_BATCH_RECORDS * 2];
static size_t call_count;
static struct {
    uint8_t head[DVM_DATA_HEADER_SIZE];
    const void* data; /* Borrowed, deliberately not copied. */
    size_t size;
    unsigned int count;
    int result;
} sent;
static unsigned int cases;
static unsigned int starts;
static unsigned int adc_configs;
static unsigned int fifo_resets;
static int fifo_reset_error;
static unsigned int stops;
static unsigned int configured_slots;
static uint32_t selected_rate;
static bool start_failure;
static bool tx_pending;
static const struct dvm_transport* expected_transport;

struct dvm_adc_s {
    unsigned int reserved;
};

static struct dvm_adc_s mock_adc;

int task_spawn(const char* name, int (*entry)(int, char**), const void* actions,
    const posix_spawnattr_t* attr, char* const argv[], char* const env[])
{
    (void)name;
    (void)entry;
    (void)actions;
    (void)attr;
    (void)argv;
    (void)env;
    abort();
}

int nsh_consolemain(int argc, char** argv)
{
    (void)argc;
    (void)argv;
    abort();
}

/* Calibration command semantics have their own service test. Fail loudly
 * if these DATA/config fixtures enter that unrelated endpoint. Correction
 * and select still link the real cal/calibration implementation.
 */
int __wrap_dvm_cal_take_local(struct dvm_calibration* cal)
{
    (void)cal;
    return 0; /* No local request is pending in the DATA fixture. */
}

int __wrap_dvm_cal_submit(struct dvm_calibration* cal, uint8_t op,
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

int __wrap_dvm_cal_step(struct dvm_calibration* cal,
    struct dvm_acquisition* acquisition, struct dvm_config* config)
{
    (void)cal;
    (void)acquisition;
    (void)config;
    abort();
}

int __wrap_dvm_cal_finish(struct dvm_calibration* cal, uint8_t* body,
    uint8_t* size, bool* local, bool* replay)
{
    (void)cal;
    (void)body;
    (void)size;
    (void)local;
    (void)replay;
    abort();
}

uint32_t __real_dvm_self_apply(const struct dvm_self_table* table,
    uint32_t rate, uint32_t code);
int32_t __real_dvm_voltage_apply(const struct dvm_cal_store* store,
    uint8_t channel, uint8_t gain, uint32_t code,
    struct dvm_voltage_segment* segment);

uint32_t __wrap_dvm_self_apply(const struct dvm_self_table* table,
    uint32_t rate, uint32_t code)
{
    assert(call_count < sizeof(calls) / sizeof(calls[0]));
    uint32_t result = __real_dvm_self_apply(table, rate, code);
    calls[call_count++] = (struct call) {
        .kind = 's',
        .table = table,
        .code = code,
        .rate = rate,
        .result = result,
    };
    return result;
}

int32_t __wrap_dvm_voltage_apply(const struct dvm_cal_store* store,
    uint8_t channel, uint8_t gain, uint32_t code,
    struct dvm_voltage_segment* segment)
{
    assert(call_count < sizeof(calls) / sizeof(calls[0]));
    int32_t result = __real_dvm_voltage_apply(store, channel, gain, code, segment);
    calls[call_count++] = (struct call) {
        .kind = 'v',
        .table = store,
        .code = code,
        .channel = channel,
        .gain = gain,
        .result = (uint32_t)result,
    };
    return result;
}

int dvm_transport_send(struct dvm_transport* transport, const void* head,
    size_t head_len, const void* data, size_t data_len)
{
    assert(transport == expected_transport);
    assert(!tx_pending && head_len == sizeof(sent.head));
    assert(data != NULL && data_len > 0);
    assert(data_len % DVM_RECORD_SIZE == 0);
    assert(data_len <= DVM_BATCH_RECORDS * DVM_RECORD_SIZE);
    memcpy(sent.head, head, head_len);
    sent.data = data;
    sent.size = data_len;
    sent.count++;
    tx_pending = sent.result == 0;
    return sent.result;
}

bool dvm_transport_tx_busy(const struct dvm_transport* transport)
{
    assert(transport == expected_transport);
    return tx_pending;
}

int dvm_transport_advance(struct dvm_transport* transport)
{
    assert(transport == expected_transport && tx_pending);
    tx_pending = false;
    return 0;
}

/* Only the physical configuration boundary is stubbed. The real parser,
 * scan planner, config application, snapshot and acquisition reset are used.
 */
int dvm_dac_set_value(uint8_t data)
{
    (void)data;
    return 0;
}

int dvm_adc_set_delay(dvm_adc_t* adc, bool delay)
{
    assert(adc == &mock_adc);
    (void)delay;
    adc_configs++;
    return 0;
}

void daq1000_gain_set(daq1000_chan_t chan, daq1000_gain_t gain)
{
    assert(chan >= 0 && chan < 2 && gain >= 0 && gain < 3);
}

void daq1000_mux_set(daq1000_chan_t chan, daq1000_mux_t mux)
{
    assert(chan >= 0 && chan < 2 && mux >= 0 && mux <= 4);
}

void dvm_adc_chan_enable(dvm_adc_t* adc, uint8_t slot, bool enable)
{
    assert(adc == &mock_adc);
    (void)enable;
    assert(slot < 8);
}

void dvm_adc_slot_configure(dvm_adc_t* adc, uint8_t slot, uint8_t path)
{
    assert(adc == &mock_adc);
    assert(slot < 8 && path < 2);
    configured_slots++;
}

float dvm_adc_set_sample_rate(dvm_adc_t* adc, uint8_t slot, float request)
{
    assert(adc == &mock_adc);
    assert(slot < 8 && request > 0);
    return request; /* Hardware quantization is outside this DATA-path test. */
}

int dvm_adc_flush_config(dvm_adc_t* adc)
{
    assert(adc == &mock_adc);
    return 0;
}

int dvm_adc_start(dvm_adc_t* adc, dvm_adc_early_cb_t callback)
{
    assert(adc == &mock_adc);
    (void)callback;
    starts++;
    if (start_failure) {
        start_failure = false;
        return -EIO;
    }
    return 0;
}

int dvm_adc_stop(dvm_adc_t* adc)
{
    assert(adc == &mock_adc);
    stops++;
    return 0;
}

int dvm_adc_reset_fifo(dvm_adc_t* adc)
{
    assert(adc == &mock_adc);
    fifo_resets++;
    return fifo_reset_error;
}

int dvm_cal_self_select(struct dvm_calibration* cal, uint32_t rate)
{
    (void)cal;
    selected_rate = rate;
    return 0;
}

static void observe_reset(void)
{
    memset(&sent, 0, sizeof(sent));
    memset(calls, 0, sizeof(calls));
    call_count = 0;
}

static void init_service(struct service* s)
{
    memset(s, 0, sizeof(*s));
    assert(!tx_pending);
    expected_transport = &s->link.transport;
    s->acquisition.adc = &mock_adc;
    s->acquisition.state = DVM_ACQ_SAMPLING;
    s->config = dvm_default_config();
    s->config.flags = 0;
    s->state = MEASURING;
    s->config.channels = 3;
    s->config.gain[0] = DVM_WIRE_GAIN_X1;
    s->config.gain[1] = DVM_WIRE_GAIN_X1;
    s->config.request_mhz = 1000000;
    s->config.rate_mhz = 1000000;
    assert(dvm_plan_scan(&s->config) == 0);
    dvm_measurement_reset(&s->measurement, &s->config);
    s->generation = 0xa7;
    observe_reset();
}

static void set_pair(struct service* s, uint8_t channel, uint8_t gain,
    uint32_t uv)
{
    struct dvm_cal_store* store = &s->calibration.active[channel];
    s->calibration.storage_ready[channel] = true;
    store->valid_gains |= 1u << gain;
    store->zero_code[gain] = ADC_MID_CODE;
    store->reference_code[gain] = ADC_MID_CODE + 1000000;
    store->reference_uv[gain] = uv;
    store->az_code[gain] = ADC_MID_CODE + 20;
}

static void set_self(struct service* s, uint8_t channel, int scale, int shift)
{
    struct dvm_self_table* table = &s->calibration.self[channel];
    table->rate_mhz = s->config.rate_mhz;
    table->fingerprint = dvm_self_fingerprint(&s->calibration.active[channel], channel);
    for (unsigned int i = 0; i < DVM_SELF_POINTS; i++) {
        int high = 6000000 + (int)i * 500000;
        int low = ADC_MID_CODE + (high - ADC_MID_CODE) * scale + shift;
        table->point[i].high = (uint32_t)high << 8;
        table->point[i].low = (uint32_t)low << 8;
    }
    assert(dvm_self_table_valid(table));
    s->calibration.self_valid[channel] = true;
}

static int32_t q26_uv(int64_t uv)
{
    int64_t value = (uv < 0 ? -uv : uv) * (INT64_C(1) << 26);
    value = (value + 500000) / 1000000;
    if (uv < 0)
        value = -value;
    assert(value >= INT32_MIN && value <= INT32_MAX);
    return (int32_t)value;
}

static uint32_t record_bits(size_t index)
{
    assert((index + 1) * DVM_RECORD_SIZE <= sent.size);
    return dvm_get_le32((const uint8_t*)sent.data + index * DVM_RECORD_SIZE + 1);
}

static void expect_frame(const struct service* s, struct adc_msg_s* records,
    uint8_t count, uint16_t sequence, uint8_t flags, uint8_t generation)
{
    assert(sent.count == 1);
    assert(sent.head[0] == (DVM_TYPE_DATA | flags));
    assert(sent.head[1] == generation);
    assert(dvm_get_le16(sent.head + 2) == sequence);
    assert(sent.data == records);
    assert(sent.size == (size_t)count * DVM_RECORD_SIZE);
    assert(!s->link.gap);
}

static int transmit_samples(struct service* s)
{
    struct adc_msg_s* records = s->link.data.records;
    assert(!tx_pending);
    int ret = dvm_link_transmit(&s->link, 0);
    if (ret < 0 || !records)
        return ret;
    assert(tx_pending && dvm_link_borrowed(&s->link) && s->link.data.records == records);
    assert(!s->link.gap); /* Accepted, even though the borrowed frame is still in flight. */
    assert(dvm_link_transmit(&s->link, 0) == 0);
    assert(tx_pending && s->link.data.records == records);
    assert(dvm_link_transmit(&s->link, POLLOUT) == 0);
    assert(!tx_pending && dvm_link_idle(&s->link) && !dvm_link_borrowed(&s->link));
    return 0;
}

/* Drive one span at the MEASURING/STOPPING boundary, then use the real TX
 * path. This fixture supplies the loop-owned discontinuity input; it does
 * not run the service loop.
 */
static int consume_and_transmit(struct service* s, struct dvm_acquisition_span* span)
{
    assert(!dvm_link_borrowed(&s->link));
    assert(s->state == MEASURING || s->state == STOPPING);
    s->link.gap |= span->gap || span->invalid;
    if (dvm_measurement_consume(&s->measurement, &s->config, &s->calibration,
            span, dvm_link_enabled(&s->link), s->state == MEASURING && !s->op))
        dvm_link_data(&s->link, span, s->generation, !(s->config.flags & DVM_CONFIG_RAW));
    return transmit_samples(s);
}

static void send_records(struct service* s, struct adc_msg_s* records,
    uint8_t count, uint8_t flags)
{
    struct dvm_acquisition_span span = {
        .records = records,
        .count = count,
        .sequence = 0xfedc,
    };
    observe_reset();
    assert(consume_and_transmit(s, &span) == 0);
    expect_frame(s, records, count, span.sequence, flags, s->generation);
    cases++;
}

static void test_default_voltage(void)
{
    struct service s;
    init_service(&s);
    s.config = dvm_default_config();
    assert(!(s.config.flags & DVM_CONFIG_RAW));
    assert(dvm_plan_scan(&s.config) == 0);
    assert(s.config.count == 3);
    struct adc_msg_s records[] = {
        { 0, ADC_MID_CODE + 1000000 },
        { 1, ADC_MID_CODE },
        { 2, ADC_MID_CODE },
    };
    send_records(&s, records, 3, DVM_DATA_VOLTAGE);
    assert(records[0].am_channel == DVM_CH0);
    assert(records[1].am_channel == DVM_AZ0);
    assert(records[2].am_channel == DVM_PC0);
    /* Frozen independent Q26 fixture for the default x0.1 trimmed slope. */
    assert(record_bits(0) == 187525426u);
    assert(record_bits(1) == 0 && record_bits(2) == 0);
    assert(call_count == 3 && s.measurement.zero[0] == 0);

    init_service(&s);
    struct adc_msg_s signed_records[] = {
        { 1, ADC_MID_CODE - 1000000 },
        { 0, ADC_MID_CODE + 1000000 },
    };
    send_records(&s, signed_records, 2, DVM_DATA_VOLTAGE);
    assert(signed_records[0].am_channel == DVM_CH1);
    assert(signed_records[1].am_channel == DVM_CH0);
    assert(record_bits(0) == (uint32_t)-18752852);
    assert(record_bits(1) == 18752751u);
    /* Negative voltage is little-endian two's complement, not ADC code. */
    assert(((const uint8_t*)sent.data)[4] == 0xfe);
}

static void test_external_ranges(void)
{
    for (uint8_t gain = 0; gain < 3; gain++) {
        struct service s;
        init_service(&s);
        for (uint8_t channel = 0; channel < 2; channel++) {
            for (uint8_t at = 0; at < 3; at++)
                set_pair(&s, channel, at, 1000000u * (channel + 1) * (at + 1));
            s.config.gain[channel] = gain;
        }
        struct adc_msg_s records[] = {
            { 1, ADC_MID_CODE + 250000 },
            { 0, ADC_MID_CODE - 250000 },
        };
        send_records(&s, records, 2, DVM_DATA_VOLTAGE);
        assert(record_bits(0) == (uint32_t)q26_uv(500000 * (gain + 1)));
        assert(record_bits(1) == (uint32_t)q26_uv(-250000 * (gain + 1)));
        assert(call_count == 2);
        assert(calls[0].table == &s.calibration.active[1] && calls[0].gain == gain);
        assert(calls[0].channel == 1 && calls[1].channel == 0);
    }

    struct service s;
    init_service(&s);
    set_pair(&s, 0, 0, 2000000);
    struct dvm_cal_point* point = &s.calibration.active[0].points[7];
    point->gain = 0;
    dvm_put_le24(point->code, ADC_MID_CODE + 250000);
    dvm_put_le32(point->uv, 750000);
    struct adc_msg_s record = { 0, ADC_MID_CODE + 250000 };
    send_records(&s, &record, 1, DVM_DATA_VOLTAGE);
    assert(record_bits(0) == (uint32_t)q26_uv(750000));

    set_pair(&s, 1, 0, 10000000);
    struct adc_msg_s rails[] = {
        { 1, ADC_MID_CODE + 4000000 },
        { 1, ADC_MID_CODE - 4000000 },
    };
    send_records(&s, rails, 2, DVM_DATA_VOLTAGE);
    assert(record_bits(0) == (uint32_t)INT32_MAX);
    assert(record_bits(1) == (uint32_t)INT32_MIN);
}

static void test_self_az_order(void)
{
    struct service s;
    init_service(&s);
    s.config.flags |= DVM_CONFIG_AZ;
    assert(dvm_plan_scan(&s.config) == 0);
    set_pair(&s, 0, 0, 1000000);
    set_pair(&s, 1, 0, 1000000);
    set_self(&s, 0, 2, 40);
    set_self(&s, 1, 1, -30);
    s.measurement.zero[0] = 17;
    s.measurement.zero[1] = -9;
    struct adc_msg_s records[] = {
        { 0, ADC_MID_CODE + 1000 },
        { 1, ADC_MID_CODE - 1000 },
        { 2, ADC_MID_CODE + 50 },
        { 3, ADC_MID_CODE + 100 },
    };
    send_records(&s, records, 4, DVM_DATA_VOLTAGE);
    assert(record_bits(0) == (uint32_t)q26_uv(2023));
    assert(record_bits(1) == (uint32_t)q26_uv(-1021));
    assert(s.measurement.zero[0] == 120 && s.measurement.zero[1] == 50);
    assert(call_count == 8);
    for (size_t i = 0; i < 4; i++) {
        assert(calls[2 * i].kind == 's' && calls[2 * i + 1].kind == 'v');
        assert(calls[2 * i].table == &s.calibration.self[i & 1]);
        assert(calls[2 * i].rate == s.config.rate_mhz);
    }
    assert(calls[0].result == ADC_MID_CODE + 2040);
    assert(calls[1].code == ADC_MID_CODE + 2023);
    assert(calls[5].code == ADC_MID_CODE + 140);
    assert(calls[7].code == ADC_MID_CODE + 70);

    /* The next input must use the previous AZ delta, not raw ground code,
     * nor a second subtraction after the external map.
     */
    struct adc_msg_s next[] = {
        { 0, ADC_MID_CODE + 1000 },
        { 1, ADC_MID_CODE - 1000 },
    };
    send_records(&s, next, 2, DVM_DATA_VOLTAGE);
    assert(record_bits(0) == (uint32_t)q26_uv(1920));
    assert(record_bits(1) == (uint32_t)q26_uv(-1080));
    assert(s.measurement.zero[0] == 120 && s.measurement.zero[1] == 50);
}

static void test_self_gates(void)
{
    for (unsigned int mode = 0; mode < 6; mode++) {
        struct service s;
        init_service(&s);
        set_pair(&s, 0, 0, 1000000);
        set_self(&s, 0, 1, 100);
        if (mode == 1)
            s.config.rate_mhz++;
        else if (mode == 2)
            s.calibration.self_valid[0] = false;
        else if (mode == 3)
            s.calibration.active[0].valid_gains = 0;
        else if (mode == 4) {
            s.calibration.active[0].valid_gains = 0;
            s.calibration.active[0].zero_ready = true;
            s.calibration.storage_ready[0] = true;
            s.calibration.active[0].pending_zero_code[0] = ADC_MID_CODE;
        } else if (mode == 5)
            s.config.gain[0] = DVM_WIRE_GAIN_X0P1;
        struct adc_msg_s record = { 0, ADC_MID_CODE + 1000 };
        send_records(&s, &record, 1, DVM_DATA_VOLTAGE);
        bool applied = mode == 0 || mode == 4;
        bool invoked = mode != 2 && mode != 3 && mode != 5;
        uint32_t expected = ADC_MID_CODE + (applied ? 1100 : 1000);
        assert(call_count == (invoked ? 2u : 1u));
        assert(calls[call_count - 1].kind == 'v');
        assert(calls[call_count - 1].code == expected);
        assert(record_bits(0) == (uint32_t)__real_dvm_voltage_apply(s.calibration.storage_ready[0] ? &s.calibration.active[0] : NULL, 0, s.config.gain[0], expected, NULL));
    }

    /* REF uses the startup ADC domain, all other sources use the default
     * ADC domain when the channel's external/pending context is available.
     */
    for (uint8_t ch = 0; ch < DVM_CHANNEL_COUNT; ch++) {
        struct service s;
        init_service(&s);
        set_pair(&s, 0, 0, 1000000);
        set_pair(&s, 1, 0, 2000000);
        set_self(&s, 0, 1, 100);
        set_self(&s, 1, 1, -200);
        s.config.scan[0] = ch;
        s.config.count = 1;
        bool applied = ch != DVM_REF0 && ch != DVM_REF1;
        uint32_t expected = ADC_MID_CODE + 1000;
        if (applied)
            expected = ch & 1 ? expected - 200 : expected + 100;
        struct adc_msg_s record = { 0, ADC_MID_CODE + 1000 };
        send_records(&s, &record, 1, DVM_DATA_VOLTAGE);
        assert(record.am_channel == ch);
        assert(call_count == (applied ? 2u : 1u));
        assert(calls[call_count - 1].channel == ch);
        assert(calls[call_count - 1].code == expected);
        const struct dvm_cal_store* store = ch < 2 ? &s.calibration.active[ch] : NULL;
        assert(record_bits(0) == (uint32_t)__real_dvm_voltage_apply(store, ch, 0, expected, NULL));
    }
}

static void test_az_baselines_and_clamp(void)
{
    for (unsigned int mode = 0; mode < 3; mode++) {
        struct service s;
        init_service(&s);
        s.config.flags |= DVM_CONFIG_AZ;
        assert(dvm_plan_scan(&s.config) == 0);
        s.calibration.active[0].pending_zero_code[0] = ADC_MID_CODE + 200;
        if (mode != 0) {
            s.calibration.active[0].zero_ready = true;
            s.calibration.storage_ready[0] = true;
        }
        if (mode == 2)
            set_pair(&s, 0, 0, 1000000);
        s.measurement.zero[0] = 7;
        struct adc_msg_s records[] = {
            { 0, ADC_MID_CODE + 1000 },
            { 2, ADC_MID_CODE + 300 },
        };
        send_records(&s, records, 2, DVM_DATA_VOLTAGE);
        assert(calls[0].code == ADC_MID_CODE + 993);
        int32_t delta = mode == 0 ? 300 : mode == 1 ? 100
                                                    : 280;
        assert(s.measurement.zero[0] == delta && s.measurement.zero[1] == 0);
        struct adc_msg_s next = { 0, ADC_MID_CODE + 1000 };
        send_records(&s, &next, 1, DVM_DATA_VOLTAGE);
        assert(calls[0].code == ADC_MID_CODE + 1000u - (uint32_t)delta);
    }

    for (unsigned int upper = 0; upper < 2; upper++) {
        struct service s;
        init_service(&s);
        s.config.flags |= DVM_CONFIG_AZ;
        s.measurement.zero[0] = upper ? -1000 : 1000;
        struct adc_msg_s record = { 0, upper ? ADC_FULL_CODE - 10 : 10 };
        send_records(&s, &record, 1, DVM_DATA_VOLTAGE);
        assert(calls[0].code == (upper ? ADC_FULL_CODE : 0u));
    }

    struct service s;
    init_service(&s);
    s.config.channels |= 1u << DVM_AZ0;
    assert(dvm_plan_scan(&s.config) == 0);
    s.measurement.zero[0] = 123;
    struct adc_msg_s records[] = {
        { 0, ADC_MID_CODE + 1000 },
        { 2, ADC_MID_CODE + 500 },
    };
    send_records(&s, records, 2, DVM_DATA_VOLTAGE);
    assert(calls[0].code == ADC_MID_CODE + 1000);
    assert(calls[1].code == ADC_MID_CODE + 500 && s.measurement.zero[0] == 123);
}

static void test_raw_bypass(void)
{
    for (uint8_t gain = 0; gain < 3; gain++) {
        for (uint8_t ch = 0; ch < DVM_CHANNEL_COUNT; ch++) {
            struct service s;
            init_service(&s);
            s.config.flags |= DVM_CONFIG_RAW | DVM_CONFIG_AZ;
            s.config.gain[0] = s.config.gain[1] = gain;
            s.config.scan[0] = ch;
            s.config.count = 1;
            set_pair(&s, 0, gain, 1000000);
            set_pair(&s, 1, gain, 2000000);
            set_self(&s, 0, 2, 40);
            set_self(&s, 1, 1, -30);
            s.measurement.zero[0] = 345;
            s.measurement.zero[1] = -567;
            struct dvm_calibration before = s.calibration;
            struct adc_msg_s records[] = {
                { 0, 0 },
                { 0, 1 },
                { 0, ADC_MID_CODE - 12345 },
                { 0, ADC_FULL_CODE },
            };
            uint32_t original[] = { 0, 1, ADC_MID_CODE - 12345, ADC_FULL_CODE };
            send_records(&s, records, 4, 0);
            for (size_t i = 0; i < 4; i++) {
                assert(record_bits(i) == original[i]);
                assert(records[i].am_channel == ch);
            }
            assert(call_count == 0);
            assert(s.measurement.zero[0] == 345 && s.measurement.zero[1] == -567);
            assert(memcmp(&before, &s.calibration, sizeof(before)) == 0);
        }
    }
}

static void test_auto_range(void)
{
    for (unsigned int raw = 0; raw < 2; raw++) {
        for (uint8_t channel = 0; channel < 2; channel++) {
            for (unsigned int low = 0; low < 2; low++) {
                struct service s;
                init_service(&s);
                s.config.flags |= DVM_CONFIG_AGC0 << channel;
                if (raw)
                    s.config.flags |= DVM_CONFIG_RAW;
                uint32_t code = low ? ADC_MID_CODE + 100 : ADC_FULL_CODE - 1;
                struct adc_msg_s record = { channel, (int32_t)code };
                send_records(&s, &record, 1, raw ? 0 : DVM_DATA_VOLTAGE);
                assert(s.measurement.next_gain[channel] == (low ? DVM_WIRE_GAIN_X10 : DVM_WIRE_GAIN_X0P1));
                assert(s.config.gain[channel] == DVM_WIRE_GAIN_X1);
                if (raw)
                    assert(record_bits(0) == code && call_count == 0);
            }
        }
    }

    /* The same raw code drives AGC even when the voltage path changes it. */
    for (unsigned int raw = 0; raw < 2; raw++) {
        struct service s;
        init_service(&s);
        set_pair(&s, 0, 0, 1000000);
        set_self(&s, 0, 2, 0);
        s.config.flags |= DVM_CONFIG_AZ | DVM_CONFIG_AGC0;
        if (raw)
            s.config.flags |= DVM_CONFIG_RAW;
        s.measurement.zero[0] = 1200000;
        struct adc_msg_s record = { 0, ADC_MID_CODE + 600000 };
        send_records(&s, &record, 1, raw ? 0 : DVM_DATA_VOLTAGE);
        assert(s.measurement.next_gain[0] == DVM_WIRE_GAIN_X10);
        assert(record_bits(0) == (raw ? ADC_MID_CODE + 600000u : 0u));
    }
}

/* Drive AGC via the public measurement consumer, with output disabled. */
static void range_fixture(struct service* s, uint32_t code)
{
    struct adc_msg_s record = { 0, (int32_t)code };
    struct dvm_acquisition_span span = { .records = &record, .count = 1, .invalid = code > ADC_FULL_CODE };
    assert(!dvm_measurement_consume(&s->measurement, &s->config, &s->calibration,
        &span, false, true));
}

static uint8_t range_decision(uint8_t gain, uint32_t code, bool automatic)
{
    struct service s;
    init_service(&s);
    s.config.gain[0] = s.measurement.next_gain[0] = gain;
    if (automatic)
        s.config.flags |= DVM_CONFIG_AGC0;
    range_fixture(&s, code);
    return s.measurement.next_gain[0];
}

static void test_range_hysteresis(void)
{
    const uint8_t wide[] = { DVM_WIRE_GAIN_X0P1, DVM_WIRE_GAIN_X1 };
    const uint8_t narrow[] = { DVM_WIRE_GAIN_X1, DVM_WIRE_GAIN_X10 };
    for (unsigned int i = 0; i < 2; i++) {
        for (int32_t sign = -1; sign <= 1; sign += 2) {
            /* Same input expressed on both code axes with a small gain mismatch:
             * the old policy asked both to leave their current range.
             */
            assert(range_decision(wide[i], ADC_MID_CODE + sign * 830350, true) == wide[i]);
            assert(range_decision(narrow[i], ADC_MID_CODE + sign * 8304900, true) == wide[i]);
            assert(range_decision(wide[i], ADC_MID_CODE + sign * 754974, true) == wide[i]);
            assert(range_decision(wide[i], ADC_MID_CODE + sign * 754973, true) == narrow[i]);
            assert(range_decision(narrow[i], ADC_MID_CODE + sign * 8304800, true) == narrow[i]);
            assert(range_decision(narrow[i], ADC_MID_CODE + sign * 8304801, true) == wide[i]);
            cases++;
        }
        assert(range_decision(narrow[i], ADC_RANGE_ERROR, true) == wide[i]);
        assert(range_decision(narrow[i], ADC_RANGE_ERROR, false) == narrow[i]);
        assert(range_decision(narrow[i], 1u << 29, true) == narrow[i]);
        cases++;
    }
    assert(range_decision(DVM_WIRE_GAIN_X10, ADC_MID_CODE, true) == DVM_WIRE_GAIN_X10);
    assert(range_decision(DVM_WIRE_GAIN_X0P1, ADC_RANGE_ERROR, true) == DVM_WIRE_GAIN_X0P1);
    cases++;

    struct service s;
    init_service(&s);
    s.config.flags |= DVM_CONFIG_AGC0;
    range_fixture(&s, ADC_MID_CODE);
    assert(s.measurement.next_gain[0] == DVM_WIRE_GAIN_X10);
    range_fixture(&s, ADC_RANGE_ERROR);
    assert(s.measurement.next_gain[0] == DVM_WIRE_GAIN_X0P1);
    range_fixture(&s, ADC_MID_CODE);
    assert(s.measurement.next_gain[0] == DVM_WIRE_GAIN_X0P1);
    cases++;
}

static void test_acquisition_to_data(void)
{
    /* Exercise the real classifier rather than trusting hand-set invalid
     * flags. This is a sealed ADC FIFO batch: good spans surround status and
     * unknown-channel records, and sequence wraps at the invalid record.
     */
    for (unsigned int raw = 0; raw < 2; raw++) {
        struct service s;
        init_service(&s);
        if (raw)
            s.config.flags |= DVM_CONFIG_RAW;
        set_pair(&s, 0, 0, 1000000);
        set_pair(&s, 1, 0, 1000000);
        set_self(&s, 0, 1, 100);
        set_self(&s, 1, 1, -200);
        dvm_acquisition_reset(&s.acquisition, 3);
        s.acquisition.sequence = 65534;
        struct dvm_acquisition_batch* batch = &s.acquisition.batches[0];
        const struct adc_msg_s input[] = {
            { 0, ADC_MID_CODE + 100 },
            { 1, ADC_RANGE_ERROR | 1 },
            { 1, ADC_MID_CODE - 100 },
            { 0, ADC_MID_CODE + 200 },
            { 7, ADC_MID_CODE },
            { 0, ADC_MID_CODE + 300 },
            { 1, ADC_MID_CODE - 300 },
        };
        memcpy(batch->records, input, sizeof(input));
        batch->used = sizeof(input) / sizeof(input[0]);
        batch->gap_after = true;
        batch->dropped_after = 3;
        s.acquisition.ready = 1;
        const uint8_t counts[] = { 1, 1, 2, 1, 2, 0 };
        const uint16_t sequences[] = { 65534, 65535, 0, 2, 3, 8 };
        size_t at = 0;
        struct dvm_acquisition_span span;
        while (dvm_acquisition_next(&s.acquisition, &span)) {
            assert(at < sizeof(counts));
            assert(span.count == counts[at] && span.sequence == sequences[at]);
            assert(span.invalid == (at == 1 || at == 3));
            observe_reset();
            struct adc_msg_s original = { 0 };
            if (span.invalid)
                original = *span.records;
            assert(consume_and_transmit(&s, &span) == 0);
            if (span.invalid || !span.count) {
                assert(sent.count == 0 && call_count == 0 && s.link.gap);
                if (span.invalid)
                    assert(memcmp(span.records, &original, sizeof(original)) == 0);
            } else {
                uint8_t flags = (raw ? 0 : DVM_DATA_VOLTAGE) | (at ? DVM_DATA_GAP : 0);
                expect_frame(&s, span.records, span.count, span.sequence, flags, s.generation);
                assert(call_count == (raw ? 0u : (size_t)span.count * 2));
                for (uint8_t i = 0; i < span.count; i++) {
                    size_t index = (size_t)(span.records - batch->records) + i;
                    uint8_t channel = input[index].am_channel;
                    int32_t uv = input[index].am_data - ADC_MID_CODE + (channel == 0 ? 100 : -200);
                    assert(span.records[i].am_channel == channel);
                    assert(record_bits(i) == (raw ? (uint32_t)input[index].am_data : (uint32_t)q26_uv(uv)));
                }
            }
            at++;
            cases++;
        }
        assert(at == sizeof(counts) && s.acquisition.sequence == 8);
        assert(s.link.gap); /* Trailing gap-only event survives without DATA. */
        struct adc_msg_s next = { 0, ADC_MID_CODE };
        send_records(&s, &next, 1, (raw ? 0 : DVM_DATA_VOLTAGE) | DVM_DATA_GAP);
    }
}

static void test_gap_and_invalid(void)
{
    for (unsigned int raw = 0; raw < 2; raw++) {
        for (unsigned int source = 0; source < 4; source++) {
            struct service s;
            init_service(&s);
            if (raw)
                s.config.flags |= DVM_CONFIG_RAW;
            if (source == 1) {
                /* An earlier gap-only span may have no DATA to carry it. */
                struct dvm_acquisition_span gap = { .gap = true };
                s.state = STOPPING;
                assert(consume_and_transmit(&s, &gap) == 0);
                assert(!sent.count && s.link.gap);
            } else if (source == 2) {
                /* Resuming paused DATA drops the old batch. */
                dvm_link_pause(&s.link, true);
                s.op = DVM_CMD_START;
                assert(advance_state(&s) == 0 && s.link.gap && !s.link.paused);
                assert(s.link.reply[0] == DVM_TYPE_RESPONSE);
                s.link.reply_len = 0;
            }
            struct adc_msg_s record = { 0, ADC_MID_CODE };
            struct dvm_acquisition_span span = {
                .records = &record,
                .count = 1,
                .sequence = 65535,
                .gap = source == 3,
            };
            assert(consume_and_transmit(&s, &span) == 0);
            expect_frame(&s, &record, 1, 65535, (raw ? 0 : DVM_DATA_VOLTAGE) | (source ? DVM_DATA_GAP : 0), s.generation);
            record = (struct adc_msg_s) { 0, ADC_MID_CODE };
            send_records(&s, &record, 1, raw ? 0 : DVM_DATA_VOLTAGE);
            cases++;
        }

        for (unsigned int kind = 0; kind < 4; kind++) {
            struct service s;
            init_service(&s);
            s.config.flags |= DVM_CONFIG_AZ | DVM_CONFIG_AGC0;
            if (raw)
                s.config.flags |= DVM_CONFIG_RAW;
            assert(dvm_plan_scan(&s.config) == 0);
            set_pair(&s, 0, 0, 1000000);
            set_self(&s, 0, 1, 100);
            s.measurement.zero[0] = 456;
            struct adc_msg_s record = {
                kind == 2 ? 2 : kind == 3 ? 255
                                          : 0,
                (int32_t)(kind == 1 ? 1u << 29 : ADC_RANGE_ERROR | 123),
            };
            struct adc_msg_s before = record;
            struct dvm_acquisition_span span = {
                .records = &record,
                .count = 1,
                .invalid = true,
            };
            assert(consume_and_transmit(&s, &span) == 0);
            assert(sent.count == 0 && call_count == 0);
            assert(memcmp(&record, &before, sizeof(record)) == 0);
            assert(s.measurement.zero[0] == 456 && s.link.gap);
            assert(s.measurement.next_gain[0] == (kind == 0 ? DVM_WIRE_GAIN_X0P1 : DVM_WIRE_GAIN_X1));
            struct adc_msg_s valid = { 0, ADC_MID_CODE + 1000000 };
            send_records(&s, &valid, 1, (raw ? 0 : DVM_DATA_VOLTAGE) | DVM_DATA_GAP);
            cases++;
        }
    }

    struct service s;
    init_service(&s);
    struct dvm_acquisition_span empty = { 0 };
    assert(consume_and_transmit(&s, &empty) == 0);
    assert(sent.count == 0 && call_count == 0 && !s.link.gap);
    empty.gap = true;
    assert(consume_and_transmit(&s, &empty) == 0);
    assert(sent.count == 0 && call_count == 0 && s.link.gap);
    struct adc_msg_s valid = { 0, ADC_MID_CODE };
    send_records(&s, &valid, 1, DVM_DATA_VOLTAGE | DVM_DATA_GAP);
}

static void test_overload_channel_mask(void)
{
    for (uint8_t channel = 0; channel < 2; channel++) {
        for (unsigned int automatic = 0; automatic < 2; automatic++) {
            struct service s;
            init_service(&s);
            s.config.channels = 1u << channel;
            s.config.flags = 0;
            if (automatic)
                s.config.flags |= DVM_CONFIG_AGC0 << channel;
            assert(dvm_plan_scan(&s.config) == 0);

            struct adc_msg_s record = { 0, ADC_RANGE_ERROR };
            struct dvm_acquisition_span span = {
                .records = &record,
                .count = 1,
                .invalid = true,
            };
            assert(consume_and_transmit(&s, &span) == 0);
            assert(s.measurement.next_gain[channel] == (automatic ? DVM_WIRE_GAIN_X0P1 : DVM_WIRE_GAIN_X1));
            assert(s.measurement.next_gain[channel ^ 1] == DVM_WIRE_GAIN_X1);
            assert(sent.count == 0 && s.link.gap);
            cases++;
        }
    }
}

static void test_full_batch_and_send_error(void)
{
    for (unsigned int raw = 0; raw < 2; raw++) {
        struct service s;
        init_service(&s);
        if (raw)
            s.config.flags |= DVM_CONFIG_RAW;
        struct adc_msg_s records[DVM_BATCH_RECORDS];
        for (unsigned int i = 0; i < DVM_BATCH_RECORDS; i++)
            records[i] = (struct adc_msg_s) { i & 1, ADC_MID_CODE + (int32_t)i };
        send_records(&s, records, DVM_BATCH_RECORDS, raw ? 0 : DVM_DATA_VOLTAGE);
        assert(sent.size == 320);
        assert(call_count == (raw ? 0 : DVM_BATCH_RECORDS));
        for (unsigned int i = 0; i < DVM_BATCH_RECORDS; i++) {
            assert(records[i].am_channel == (i & 1));
            uint32_t expected = raw ? ADC_MID_CODE + i : (uint32_t)__real_dvm_voltage_apply(s.calibration.storage_ready[i & 1] ? &s.calibration.active[i & 1] : NULL, i & 1, 0, ADC_MID_CODE + i, NULL);
            assert(record_bits(i) == expected);
        }
    }
    struct service s;
    init_service(&s);
    struct adc_msg_s record = { 0, ADC_MID_CODE };
    struct dvm_acquisition_span span = { .records = &record, .count = 1, .gap = true };
    sent.result = -EIO;
    assert(consume_and_transmit(&s, &span) == -EIO);
    assert(sent.count == 1 && call_count == 1);
    assert(s.link.gap && s.link.data.records == &record && !tx_pending);
    assert(sent.head[0] == (DVM_TYPE_DATA | DVM_DATA_VOLTAGE | DVM_DATA_GAP));
    uint8_t offered_generation = s.generation;
    /* Even a retry uses the wire metadata captured when the span was offered. */
    s.generation++;
    s.config.flags |= DVM_CONFIG_RAW;
    observe_reset();
    sent.result = -EAGAIN;
    assert(transmit_samples(&s) == -EAGAIN);
    assert(sent.head[1] == offered_generation);
    assert(sent.head[0] == (DVM_TYPE_DATA | DVM_DATA_VOLTAGE | DVM_DATA_GAP));
    assert(s.link.gap && s.link.data.records == &record && !tx_pending);
    observe_reset();
    assert(transmit_samples(&s) == 0 && call_count == 0);
    assert(s.generation != sent.head[1]);
    expect_frame(&s, &record, 1, span.sequence, DVM_DATA_VOLTAGE | DVM_DATA_GAP, offered_generation);
    cases++;
}

static void test_raw_config_switch(void)
{
    struct service s;
    init_service(&s);
    set_pair(&s, 0, 0, 1000000);
    set_pair(&s, 1, 0, 1000000);
    set_self(&s, 0, 1, 100);
    set_self(&s, 1, 1, -200);
    const uint8_t args[] = {
        DVM_PARAM_CHANNELS,
        3,
        0,
        DVM_PARAM_RATE_MHZ,
        0x40,
        0x42,
        0x0f,
        0,
        DVM_PARAM_CH0_GAIN,
        0,
        DVM_PARAM_CH1_GAIN,
        0,
        DVM_PARAM_CH0_AUTO_GAIN,
        0,
        DVM_PARAM_CH1_AUTO_GAIN,
        0,
        DVM_PARAM_AUTO_ZERO,
        1,
        DVM_PARAM_PRE_CHARGE,
        0,
        DVM_PARAM_DAC_CODE,
        140,
        DVM_PARAM_RAW,
        0,
    };
    assert(sizeof(args) + DVM_COMMAND_HEADER_SIZE <= DVM_COMMAND_MAX);
    struct dvm_calibration before = s.calibration;
    const uint8_t modes[] = { 1, 1, 0, 0, 1 };
    for (size_t at = 0; at < sizeof(modes); at++) {
        bool raw = modes[at] != 0;
        struct request cmd = {
            .body = { DVM_TYPE_COMMAND | DVM_CMD_SET, (uint8_t)at },
            .len = sizeof(args) + DVM_COMMAND_HEADER_SIZE,
        };
        memcpy(cmd.body + DVM_COMMAND_HEADER_SIZE, args, sizeof(args));
        cmd.body[cmd.len - 1] = modes[at];
        tx_pending = true; /* Admit the request, then wait for the TX boundary. */
        receive_command(&s, &cmd);
        assert(advance_state(&s) == 0 && s.op == DVM_CMD_SET);
        tx_pending = false;
        assert(s.op == DVM_CMD_SET && !s.link.reply_len);
        assert(((s.next.flags & DVM_CONFIG_RAW) != 0) == raw);
        uint8_t previous_generation = s.generation;
        unsigned int previous_starts = starts;
        unsigned int previous_configs = adc_configs;
        bool changed = at == 0 || modes[at] != modes[at - 1];
        bool hardware = at == 0;
        bool pending_gap = at == 1 || at == 2; /* Same-value and RAW-only SET preserve it. */
        s.link.gap = pending_gap;
        configured_slots = 0;
        s.acquisition.batches[0].used = 1;
        s.measurement.zero[0] = 33;
        assert(advance_state(&s) == 0 && !s.op);
        assert(starts == previous_starts + hardware && configured_slots == (hardware ? 2 : 0));
        assert(adc_configs == previous_configs + hardware);
        assert(s.generation == (uint8_t)(previous_generation + changed));
        assert((s.state == MEASURING) && s.link.gap == (hardware || pending_gap));
        assert(s.measurement.zero[0] == (changed ? 0 : 33) && s.measurement.zero[1] == 0);
        assert(s.acquisition.batches[0].used == !hardware);
        assert(s.acquisition.channel_mask == 15);
        assert(s.link.reply_len == DVM_RESPONSE_MAX);
        assert(s.link.reply[0] == DVM_TYPE_RESPONSE && s.link.reply[1] == at);
        assert(s.link.reply[2] == s.generation);
        assert(s.link.reply[3] & DVM_CONFIG_RUN);
        assert(!(s.config.flags & DVM_CONFIG_RUN));
        assert(((s.link.reply[3] & DVM_CONFIG_RAW) != 0) == raw);
        assert(dvm_get_le32(s.link.reply + 8) == 1000000);
        s.link.reply_len = 0;
        s.measurement.zero[0] = 7;
        struct adc_msg_s records[] = {
            { 0, ADC_MID_CODE + 1000 },
            { 2, ADC_MID_CODE + 50 },
        };
        send_records(&s, records, 2,
            (raw ? 0 : DVM_DATA_VOLTAGE) | ((hardware || pending_gap) ? DVM_DATA_GAP : 0));
        assert(record_bits(0) == (raw ? ADC_MID_CODE + 1000u : (uint32_t)q26_uv(1093)));
        assert(s.measurement.zero[0] == (raw ? 7 : 130));
        assert(call_count == (raw ? 0u : 4u));
        assert(memcmp(&s.calibration, &before, sizeof(before)) == 0);
    }

    /* Rejected RAW values never replace the effective config or DATA mode. */
    struct dvm_config current = s.config;
    struct request rejected = s.command;
    rejected.body[1]++;
    rejected.body[rejected.len - 1] = 2;
    receive_command(&s, &rejected);
    assert(!s.op && s.link.reply_len == DVM_RESPONSE_HEADER_SIZE);
    assert(s.link.reply[0] == (DVM_TYPE_RESPONSE | DVM_RESULT_INVALID) && s.link.reply[1] == rejected.body[1]);
    assert(memcmp(&s.config, &current, sizeof(current)) == 0);
    const uint8_t duplicate[] = { DVM_PARAM_RAW, 1, DVM_PARAM_RAW, 0 };
    assert(!dvm_parse_config(&s.next, duplicate, sizeof(duplicate)));
    const uint8_t truncated[] = { DVM_PARAM_RAW };
    assert(!dvm_parse_config(&s.next, truncated, sizeof(truncated)));
    assert(memcmp(&s.config, &current, sizeof(current)) == 0);
    cases += 3;
}

static void test_rate_selection_at_config_boundary(void)
{
    struct service s;
    init_service(&s);
    uint32_t previous = s.config.rate_mhz;
    selected_rate = previous;
    s.next = s.config;
    s.next.request_mhz = 12500000;
    start_failure = true;
    int result;
    assert(apply_config(&s, &result) == 0 && result == -EIO);
    assert((s.state == MEASURING) && s.config.rate_mhz == previous && selected_rate == previous);
    assert(apply_config(&s, &result) == 0 && result == 0);
    assert((s.state == MEASURING) && s.config.rate_mhz == 12500000 && selected_rate == 12500000);
    cases += 2;
}

static void test_hardware_gain_boundary(void)
{
    struct service s;
    init_service(&s);
    s.next = s.config;
    s.next.gain[0] = DVM_WIRE_GAIN_X0P1;
    configured_slots = 0;
    unsigned int before_starts = starts;
    unsigned int before_stops = stops;
    unsigned int before_configs = adc_configs;
    int result;
    assert(apply_config(&s, &result) == 0 && result == 0);
    assert(starts == before_starts + 1 && adc_configs == before_configs + 1);
    assert(stops == before_stops && configured_slots == 0 && s.link.gap);
    assert((s.state == MEASURING) && s.config.gain[0] == DVM_WIRE_GAIN_X0P1);

    cases++;
}

static void test_data_pause(void)
{
    struct service s;
    init_service(&s);
    s.config.flags |= DVM_CONFIG_AGC0 | DVM_CONFIG_AZ;
    assert(dvm_plan_scan(&s.config) == 0);
    set_pair(&s, 0, DVM_WIRE_GAIN_X1, 2000000);
    unsigned int before_starts = starts;
    unsigned int before_stops = stops;
    unsigned int before_resets = fifo_resets;
    dvm_link_pause(&s.link, true);
    struct adc_msg_s paused[] = {
        { 0, ADC_MID_CODE + 100 },
        { 2, ADC_MID_CODE + 50 },
    };
    struct dvm_acquisition_span span = { .records = paused, .count = 2, .gap = true };
    assert(consume_and_transmit(&s, &span) == 0 && sent.count == 0 && call_count == 0);
    assert(s.link.gap);
    assert(s.measurement.zero[0] == 30 && s.measurement.next_gain[0] == DVM_WIRE_GAIN_X10);
    assert(paused[0].am_data == ADC_MID_CODE + 100);
    assert((s.state == MEASURING) && starts == before_starts && stops == before_stops);

    s.acquisition.batches[0].used = 1;
    s.acquisition.sequence = 16;
    fifo_reset_error = -EIO;
    s.op = DVM_CMD_START;
    assert(advance_state(&s) == 0);
    assert(s.link.reply[0] == (DVM_TYPE_RESPONSE | DVM_RESULT_FAILED));
    assert(s.link.paused && s.acquisition.batches[0].used == 1 && s.link.gap);
    s.link.reply_len = 0;
    fifo_reset_error = 0;
    s.op = DVM_CMD_START;
    assert(advance_state(&s) == 0);
    assert(s.link.reply[0] == DVM_TYPE_RESPONSE && !s.link.paused && (s.state == MEASURING));
    s.link.reply_len = 0;
    assert(s.acquisition.batches[0].used == 0 && s.acquisition.sequence == 16 && s.measurement.zero[0] == 30);
    assert(fifo_resets == before_resets + 2 && starts == before_starts && stops == before_stops);
    s.op = DVM_CMD_START;
    assert(advance_state(&s) == 0);
    assert(s.link.reply[0] == DVM_TYPE_RESPONSE && fifo_resets == before_resets + 2);
    s.link.reply_len = 0;
    struct adc_msg_s fresh[] = { { 0, ADC_MID_CODE + 500 } };
    send_records(&s, fresh, 1, DVM_DATA_VOLTAGE | DVM_DATA_GAP);
    struct adc_msg_s next[] = { { 0, ADC_MID_CODE + 501 } };
    send_records(&s, next, 1, DVM_DATA_VOLTAGE);

    /* An idle START begins a new stream, unlike a restart or a paused START. */
    s.state = IDLE;
    s.acquisition.state = DVM_ACQ_STOPPED;
    s.link.gap = true;
    uint8_t body[DVM_CONFIG_SIZE];
    snapshot(&s, body);
    assert(!(body[1] & DVM_CONFIG_RUN));
    start_failure = true;
    s.op = DVM_CMD_START;
    assert(advance_state(&s) == 0 && s.state == IDLE && s.link.gap);
    assert(s.link.reply[0] == (DVM_TYPE_RESPONSE | DVM_RESULT_FAILED));
    s.link.reply_len = 0;
    s.op = DVM_CMD_START;
    assert(advance_state(&s) == 0 && s.state == MEASURING && !s.link.gap);
    assert(s.link.reply[0] == DVM_TYPE_RESPONSE);
    snapshot(&s, body);
    assert(body[1] & DVM_CONFIG_RUN);
    cases++;
}

static void test_repeated_automatic_setting(void)
{
    struct service s;
    init_service(&s);
    s.config.flags |= DVM_CONFIG_AGC0;
    s.next = s.config;
    s.next.gain[0] = DVM_WIRE_GAIN_X0P1;
    s.op = DVM_CMD_SET;
    unsigned int before_starts = starts;
    uint8_t before_generation = s.generation;
    int result;
    assert(apply_config(&s, &result) == 0 && result == 0);
    assert(s.config.gain[0] == DVM_WIRE_GAIN_X1);
    assert(starts == before_starts && s.generation == before_generation);
    cases++;
}

int main(void)
{
    test_default_voltage();
    test_external_ranges();
    test_self_az_order();
    test_self_gates();
    test_az_baselines_and_clamp();
    test_raw_bypass();
    test_range_hysteresis();
    test_auto_range();
    test_acquisition_to_data();
    test_gap_and_invalid();
    test_overload_channel_mask();
    test_full_batch_and_send_error();
    test_raw_config_switch();
    test_rate_selection_at_config_boundary();
    test_hardware_gain_boundary();
    test_data_pause();
    test_repeated_automatic_setting();
    printf("DATA path: %u cases PASS (real acquisition/measurement/cal-correction/config/link/self/voltage; "
           "transport/hardware stubs)\n",
        cases);
    return 0;
}
