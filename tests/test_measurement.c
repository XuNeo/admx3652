#include "cal/voltage.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "acquisition.h"
#include "cal/calibration.h"
#include "config.h"
#include "measurement.h"

#define MID 0x800000
#define FULL 0xffffff
#define OVERLOAD (1u << 30)

/* Fake only the calibration worker boundary. Expectations pin down order,
 * exact inputs and segment lifetime; unexpected calls fail immediately.
 */
struct call {
    char kind;
    uint8_t ch;
    uint8_t gain;
    uint32_t code;
    int32_t result;
    bool used_segment;
};

static struct dvm_config cfg;
static struct dvm_measurement m;
static const struct call* expected;
static size_t remaining;
static unsigned int cases;

static const struct call* check_call(const struct dvm_calibration* cal, char kind,
    uint8_t ch)
{
    assert(cal == NULL);
    assert(remaining > 0);
    const struct call* call = expected++;
    remaining--;
    assert(call->kind == kind && call->ch == ch);
    return call;
}

uint32_t dvm_cal_correct(const struct dvm_calibration* cal, const struct dvm_config* config,
    uint8_t ch, uint32_t code)
{
    const struct call* call = check_call(cal, 'C', ch);
    assert(config == &cfg && code == call->code);
    return call->result;
}

uint32_t dvm_cal_baseline(const struct dvm_calibration* cal, const struct dvm_config* config,
    uint8_t input)
{
    const struct call* call = check_call(cal, 'B', input);
    assert(config == &cfg);
    return call->result;
}

int32_t dvm_cal_voltage(const struct dvm_calibration* cal, uint8_t ch, uint8_t gain,
    uint32_t code, struct dvm_voltage_segment* segment)
{
    const struct call* call = check_call(cal, 'V', ch);
    assert(gain == call->gain && code == call->code);
    if (ch <= DVM_CH1) {
        assert(segment);
        assert(segment->low_code == (call->used_segment ? (uint32_t)ch + 1 : 0));
        if (!call->used_segment) {
            assert(!segment->high_code && !segment->low_uv && !segment->high_uv);
            segment->low_code = (uint32_t)ch + 1;
        }
    } else {
        assert(!segment);
    }
    return call->result;
}

static void init(void)
{
    assert(remaining == 0);
    cfg = (struct dvm_config) {
        .channels = DVM_CHANNEL_MASK,
        .gain = { DVM_WIRE_GAIN_X1, DVM_WIRE_GAIN_X1 },
        .scan = { DVM_CH1, DVM_AZ0, DVM_CH0, DVM_AZ1, DVM_REF0, DVM_DAC1 },
        .count = 6,
    };
    dvm_measurement_reset(&m, &cfg);
}

static void expect_calls(const struct call* calls, size_t count)
{
    assert(remaining == 0);
    expected = calls;
    remaining = count;
}

#define EXPECT(calls) expect_calls((calls), sizeof(calls) / sizeof((calls)[0]))

static bool consume(struct adc_msg_s* records, uint8_t count, bool gap,
    bool invalid, bool output, bool auto_range)
{
    struct dvm_acquisition_span span = { records, count, 0xfffe, gap, invalid };
    bool ready = dvm_measurement_consume(&m, &cfg, NULL, &span, output, auto_range);
    assert(span.records == records && span.count == count && span.sequence == 0xfffe);
    assert(span.gap == gap && span.invalid == invalid);
    assert(remaining == 0);
    cases++;
    return ready;
}

static void expect_record(const struct adc_msg_s* record, uint8_t ch, uint32_t bits)
{
    assert(record->am_channel == ch);
    assert(dvm_get_le32((const uint8_t*)record + 1) == bits);
}

static void test_reset_and_configured(void)
{
    init();
    m.zero[0] = 31;
    m.zero[1] = -42;
    cfg.gain[0] = DVM_WIRE_GAIN_X10;
    cfg.gain[1] = DVM_WIRE_GAIN_X0P1;
    dvm_measurement_configured(&m, &cfg);
    assert(m.zero[0] == 31 && m.zero[1] == -42);
    assert(m.next_gain[0] == DVM_WIRE_GAIN_X10 && m.next_gain[1] == DVM_WIRE_GAIN_X0P1);
    m.next_gain[1] = DVM_WIRE_GAIN_X1;
    dvm_measurement_clear_zero(&m);
    assert(!m.zero[0] && !m.zero[1]);
    assert(m.next_gain[0] == DVM_WIRE_GAIN_X10 && m.next_gain[1] == DVM_WIRE_GAIN_X1);
    dvm_measurement_reset(&m, &cfg);
    assert(!m.zero[0] && !m.zero[1]);
    assert(m.next_gain[0] == DVM_WIRE_GAIN_X10 && m.next_gain[1] == DVM_WIRE_GAIN_X0P1);
}

static void test_correction_order(void)
{
    for (uint8_t gain = 0; gain < 3; gain++) {
        init();
        cfg.flags |= DVM_CONFIG_AZ | DVM_CONFIG_AGC0;
        cfg.gain[0] = gain;
        cfg.gain[1] = (gain + 1) % 3;
        dvm_measurement_configured(&m, &cfg);
        m.zero[0] = 1000;
        m.zero[1] = -1000;
        struct adc_msg_s records[] = {
            { 2, MID + 1 },
            { 0, MID - 1 },
            { 1, MID + 50 },
            { 3, MID - 50 },
            { 2, MID + 2 },
            { 0, MID - 2 },
            { 4, MID },
            { 5, MID },
        };
        const struct call calls[] = {
            { 'C', DVM_CH0, 0, MID + 1, 500, false },
            { 'V', DVM_CH0, gain, 0, INT32_MIN, false },
            { 'C', DVM_CH1, 0, MID - 1, FULL - 500, false },
            { 'V', DVM_CH1, cfg.gain[1], FULL, INT32_MAX, false },
            { 'C', DVM_AZ0, 0, MID + 50, MID + 200, false },
            { 'B', 0, 0, 0, MID + 20, false },
            { 'V', DVM_AZ0, gain, MID + 200, -1, false },
            { 'C', DVM_AZ1, 0, MID - 50, MID - 100, false },
            { 'B', 1, 0, 0, MID - 30, false },
            { 'V', DVM_AZ1, cfg.gain[1], MID - 100, 1, false },
            { 'C', DVM_CH0, 0, MID + 2, MID + 500, false },
            { 'V', DVM_CH0, gain, MID + 320, -123456, true },
            { 'C', DVM_CH1, 0, MID - 2, MID - 500, false },
            { 'V', DVM_CH1, cfg.gain[1], MID - 430, 123456, true },
            { 'C', DVM_REF0, 0, MID, MID, false },
            { 'V', DVM_REF0, gain, MID, -321, false },
            { 'C', DVM_DAC1, 0, MID, MID + 3, false },
            { 'V', DVM_DAC1, cfg.gain[1], MID + 3, 321, false },
        };
        EXPECT(calls);
        assert(consume(records, 8, false, false, true, true));
        assert(m.zero[0] == 180 && m.zero[1] == -70);
        static const uint8_t channels[] = { DVM_CH0, DVM_CH1, DVM_AZ0, DVM_AZ1,
            DVM_CH0, DVM_CH1, DVM_REF0, DVM_DAC1 };
        static const int32_t bits[] = { INT32_MIN, INT32_MAX, -1, 1, -123456, 123456, -321, 321 };
        for (size_t i = 0; i < 8; i++)
            expect_record(&records[i], channels[i], (uint32_t)bits[i]);
        /* AGC used raw headroom, not the corrected value of 0. */
        static const uint8_t up[] = { DVM_WIRE_GAIN_X10, DVM_WIRE_GAIN_X1, DVM_WIRE_GAIN_X10 };
        assert(m.next_gain[0] == up[gain] && m.next_gain[1] == cfg.gain[1]);

        struct adc_msg_s next = { 2, MID };
        const struct call fresh[] = {
            { 'C', DVM_CH0, 0, MID, MID, false },
            { 'V', DVM_CH0, gain, MID - 180, -99, false },
        };
        EXPECT(fresh);
        assert(consume(&next, 1, false, false, true, false));
        expect_record(&next, DVM_CH0, (uint32_t)-99);
    }
}

static void test_pause_and_raw(void)
{
    init();
    cfg.flags |= DVM_CONFIG_AZ | DVM_CONFIG_AGC0;
    m.zero[0] = 5;
    m.zero[1] = -10;
    const struct adc_msg_s original[] = { { 2, MID }, { 1, MID + 200 }, { 0, FULL },
        { 3, MID - 100 }, { 4, 0 }, { 5, MID + 2 } };
    struct adc_msg_s records[6];
    memcpy(records, original, sizeof(records));
    const struct call paused[] = {
        { 'C', DVM_AZ0, 0, MID + 200, MID + 300, false },
        { 'B', 0, 0, 0, MID + 80, false },
        { 'C', DVM_AZ1, 0, MID - 100, MID - 90, false },
        { 'B', 1, 0, 0, MID, false },
    };
    EXPECT(paused);
    assert(!consume(records, 6, true, false, false, true));
    assert(memcmp(records, original, sizeof(records)) == 0);
    assert(m.zero[0] == 220 && m.zero[1] == -90);
    assert(m.next_gain[0] == DVM_WIRE_GAIN_X10);

    cfg.flags |= DVM_CONFIG_RAW;
    dvm_measurement_configured(&m, &cfg);
    assert(!consume(records, 6, false, false, false, true));
    assert(memcmp(records, original, sizeof(records)) == 0);
    assert(m.next_gain[0] == DVM_WIRE_GAIN_X10);
    assert(consume(records, 6, false, false, true, false));
    for (size_t i = 0; i < 6; i++)
        expect_record(&records[i], cfg.scan[original[i].am_channel], original[i].am_data);
    assert(m.zero[0] == 220 && m.zero[1] == -90);

    cfg.flags &= ~(DVM_CONFIG_RAW | DVM_CONFIG_AZ);
    memcpy(records, original, sizeof(records));
    assert(!consume(records, 6, false, false, false, false));
    assert(memcmp(records, original, sizeof(records)) == 0);
    const struct call unzeroed[] = {
        { 'C', DVM_CH0, 0, MID, MID, false },
        { 'V', DVM_CH0, DVM_WIRE_GAIN_X1, MID, -99, false },
    };
    EXPECT(unzeroed);
    assert(consume(records, 1, false, false, true, false));
    assert(m.zero[0] == 220 && m.zero[1] == -90);
}

static uint8_t range_decision(uint8_t gain, uint32_t code)
{
    init();
    cfg.flags |= DVM_CONFIG_RAW | DVM_CONFIG_AGC0;
    cfg.gain[0] = gain;
    dvm_measurement_configured(&m, &cfg);
    struct adc_msg_s record = { 2, (int32_t)code };
    assert(consume(&record, 1, false, false, true, true));
    expect_record(&record, DVM_CH0, code);
    assert(m.next_gain[1] == cfg.gain[1]);
    return m.next_gain[0];
}

static void test_range_hysteresis(void)
{
    const uint32_t enter = (MID - 1) * 9 / 100;
    const uint32_t leave = (MID - 1) * 99 / 100 + 80;
    for (int sign = -1; sign <= 1; sign += 2) {
        for (uint8_t gain = 0; gain < 3; gain++) {
            static const uint8_t up[] = { DVM_WIRE_GAIN_X10, DVM_WIRE_GAIN_X1, DVM_WIRE_GAIN_X10 };
            static const uint8_t down[] = { DVM_WIRE_GAIN_X0P1, DVM_WIRE_GAIN_X0P1, DVM_WIRE_GAIN_X1 };
            assert(range_decision(gain, MID + sign * (int32_t)(enter - 1)) == up[gain]);
            assert(range_decision(gain, MID + sign * (int32_t)enter) == gain);
            assert(range_decision(gain, MID + sign * (int32_t)leave) == gain);
            assert(range_decision(gain, MID + sign * (int32_t)(leave + 1)) == down[gain]);
        }
    }

    init();
    cfg.flags |= DVM_CONFIG_RAW | DVM_CONFIG_AGC0;
    struct adc_msg_s records[] = { { 2, MID }, { 2, FULL }, { 2, MID } };
    assert(consume(records, 3, false, false, true, true));
    assert(m.next_gain[0] == DVM_WIRE_GAIN_X0P1);
    dvm_measurement_configured(&m, &cfg);
    struct adc_msg_s one = { 2, MID };
    assert(!consume(&one, 1, false, false, false, false));
    assert(m.next_gain[0] == DVM_WIRE_GAIN_X1);
    cfg.flags &= ~DVM_CONFIG_AGC0;
    assert(!consume(&one, 1, false, false, false, true));
    assert(m.next_gain[0] == DVM_WIRE_GAIN_X1);
    cfg.flags |= DVM_CONFIG_AGC0;
    cfg.channels = DVM_CONFIG_CH1;
    assert(!consume(&one, 1, false, false, false, true));
    assert(m.next_gain[0] == DVM_WIRE_GAIN_X1);
}

static void test_invalid_and_gap(void)
{
    init();
    cfg.flags |= DVM_CONFIG_AZ | DVM_CONFIG_AGC0 | DVM_CONFIG_AGC1;
    m.zero[0] = 100;
    m.zero[1] = -100;
    struct adc_msg_s record = { 0, MID };
    assert(!consume(&record, 1, false, false, false, true));
    assert(m.next_gain[1] == DVM_WIRE_GAIN_X10);
    record.am_data = (int32_t)(OVERLOAD | MID);
    for (uint8_t slot = 0; slot <= cfg.count; slot++) {
        record.am_channel = slot;
        struct adc_msg_s before = record;
        assert(!consume(&record, 1, false, true, true, false));
        assert(m.next_gain[1] == DVM_WIRE_GAIN_X10);
        if (slot != 0) {
            assert(!consume(&record, 1, false, true, false, true));
            assert(m.next_gain[1] == DVM_WIRE_GAIN_X10);
        }
        assert(memcmp(&before, &record, sizeof(record)) == 0);
    }
    record.am_channel = 0;
    record.am_data = (int32_t)(0x20000000u | MID);
    assert(!consume(&record, 1, false, true, true, true));
    assert(m.next_gain[1] == DVM_WIRE_GAIN_X10);
    record.am_data = (int32_t)(OVERLOAD | MID);
    assert(!consume(&record, 1, false, true, true, true));
    assert(m.next_gain[1] == DVM_WIRE_GAIN_X0P1);
    assert(record.am_channel == 0 && record.am_data == (int32_t)(OVERLOAD | MID));
    assert(m.zero[0] == 100 && m.zero[1] == -100);

    cfg.flags |= DVM_CONFIG_RAW;
    assert(!consume(NULL, 0, false, false, true, true));
    assert(!consume(NULL, 0, true, false, true, true));
    record.am_data = MID;
    assert(consume(&record, 1, false, false, true, true));
    expect_record(&record, DVM_CH1, MID);
    assert(m.next_gain[1] == DVM_WIRE_GAIN_X0P1);
    record.am_channel = 0;
    record.am_data = MID;
    assert(consume(&record, 1, false, false, true, true));
    expect_record(&record, DVM_CH1, MID);
}

int main(void)
{
    test_reset_and_configured();
    test_correction_order();
    test_pause_and_raw();
    test_range_hysteresis();
    test_invalid_and_gap();
    printf("measurement: %u spans passed\n", cases);
    return 0;
}
