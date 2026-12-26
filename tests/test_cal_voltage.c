#include <assert.h>
#include <limits.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cal/store.h"
#include "cal/voltage.h"

#define CODE_MAX 0xffffffu
#define MID 0x800000u
#define SCALE 67108864.0

static int32_t voltage_apply(const struct dvm_cal_store* store, uint8_t channel,
    uint8_t gain, uint32_t code)
{
    return dvm_voltage_apply(store && channel < 2 ? &store[channel] : NULL, channel, gain, code, NULL);
}

struct anchor {
    uint32_t code;
    uint32_t uv;
};

static uint32_t g_random = 0x98fe5432;
static unsigned int g_checks;
static double g_external_error;
static double g_default_error;

static uint32_t random_code(void)
{
    g_random ^= g_random << 13;
    g_random ^= g_random >> 17;
    g_random ^= g_random << 5;
    return g_random & CODE_MAX;
}

static void point_set(struct dvm_cal_store* store, unsigned int slot,
    uint8_t channel, uint8_t gain, uint32_t code,
    uint32_t uv)
{
    struct dvm_cal_point* point = &store[channel].points[slot];
    dvm_put_le24(point->code, code);
    dvm_put_le32(point->uv, uv);
    point->gain = gain;
}

static int anchor_compare(const void* first, const void* second)
{
    const struct anchor* a = first;
    const struct anchor* b = second;
    return (a->code > b->code) - (a->code < b->code);
}

/* Independent host-only translation of SDK Calibration.voltage_at and
 * code_to_voltage: sort the anchors and calculate in double precision.
 */

static double reference(const struct dvm_cal_store* store, uint8_t channel,
    uint8_t gain, uint32_t code)
{
    static const double frontend[] = { 1.0, 0.1, 10.0 };
    static const double trim[2][3] = {
        { 0.9999946291378461, 0.9999835200564443, 1.0 },
        { 1.0, 1.0, 1.0 }
    };
    uint32_t zero = MID;

    if (store != NULL && channel < 2) {
        if (store[channel].valid_gains & (1u << gain)) {
            zero = store[channel].zero_code[gain];
            uint32_t high = store[channel].reference_code[gain];
            uint32_t uv = store[channel].reference_uv[gain];
            if (code <= zero || code >= high) {
                return (uv / 1000000.0 * ((double)code - zero) / (high - zero));
            }

            struct anchor anchors[DVM_CAL_MAX_POINTS + 2] = { { zero, 0 },
                { high, uv } };
            unsigned int count = 2;
            for (unsigned int i = 0; i < DVM_CAL_MAX_POINTS; i++) {
                const struct dvm_cal_point* point = &store[channel].points[i];
                if (point->gain == gain && dvm_get_le32(point->uv) != 0) {
                    anchors[count].code = dvm_get_le24(point->code);
                    anchors[count++].uv = dvm_get_le32(point->uv);
                }
            }

            qsort(anchors, count, sizeof(anchors[0]), anchor_compare);
            for (unsigned int i = 1; i < count; i++) {
                if (code < anchors[i].code) {
                    const struct anchor* low = &anchors[i - 1];
                    const struct anchor* upper = &anchors[i];
                    return (low->uv + (double)(code - low->code) * (upper->uv - low->uv) / (upper->code - low->code)) / 1000000.0;
                }
            }

            assert(0);
        }

        if (store[channel].zero_ready) {
            zero = store[channel].pending_zero_code[gain];
        }
    }

    double voltage = ((double)code - zero) * 2.34410646 / MID / frontend[gain];
    return channel < 2 ? voltage * trim[channel][gain] : voltage;
}

static void check(const struct dvm_cal_store* store, uint8_t channel,
    uint8_t gain, uint32_t code)
{
    double expected = reference(store, channel, gain, code) * SCALE;
    int32_t actual = voltage_apply(store, channel, gain, code);
    bool external = store != NULL && channel < 2 && (store[channel].valid_gains & (1u << gain));
    if (expected < INT32_MIN) {
        expected = INT32_MIN;
    } else if (expected > INT32_MAX) {
        expected = INT32_MAX;
    }

    double error = fabs(actual - expected);
    double* maximum = external ? &g_external_error : &g_default_error;
    if (error > *maximum) {
        *maximum = error;
    }

    /* The exact external rational rounds within half an LSB. Allow only
     * double-reference arithmetic noise beyond that bound. Fallback has
     * an additional coefficient error; its public test limit is one LSB.
     */

    if (error > (external ? 0.500002 : 1.0)) {
        fprintf(stderr, "ch=%u gain=%u code=%u actual=%d expected=%.12f\n",
            channel, gain, code, actual, expected);
        assert(0);
    }

    g_checks++;
}

static void full_store(struct dvm_cal_store store[2])
{
    static const uint32_t refs[] = { 2000009, 9999981, 200007 };
    static const uint32_t spans[] = { 7100000, 3500000, 7200000 };
    static const uint32_t fraction[] = { 150000, 385000, 610000, 840000 };
    for (uint8_t ch = 0; ch < 2; ch++) {
        store[ch].zero_ready = true;
        store[ch].valid_gains = 7;
        for (uint8_t gain = 0; gain < 3; gain++) {
            uint32_t zero = MID + ch * 1000 + gain * 300;
            store[ch].pending_zero_code[gain] = zero + 500;
            store[ch].zero_code[gain] = zero;
            store[ch].reference_code[gain] = zero + spans[gain];
            store[ch].reference_uv[gain] = refs[gain];
            store[ch].az_code[gain] = MID + 29;
            for (unsigned int i = 0; i < 2; i++) {
                unsigned int slot = ((gain * 2 + i) * 3) % DVM_CAL_MAX_POINTS;
                point_set(store, slot, ch, gain,
                    zero + spans[gain] * (i + 1) / 5,
                    (uint64_t)refs[gain] * fraction[i] / 1000000);
            }
        }
    }
}

static void test_default(void)
{
    struct dvm_cal_store store[2] = { 0 };
    static const uint32_t codes[] = { 0, 1, MID / 2, MID - 1, MID, MID + 1,
        MID + MID / 2, CODE_MAX - 1, CODE_MAX };
    for (uint8_t gain = 0; gain < 3; gain++) {
        for (unsigned int ch = 0; ch <= UINT8_MAX; ch++) {
            for (unsigned int i = 0; i < sizeof(codes) / sizeof(codes[0]); i++) {
                check(NULL, ch, gain, codes[i]);
                check(store, ch, gain, codes[i]);
            }

            assert(voltage_apply(NULL, ch, gain, MID) == 0);
        }

        for (uint8_t ch = 0; ch < 3; ch++) {
            for (unsigned int i = 0; i < 50000; i++) {
                check(store, ch, gain, random_code());
            }
        }
    }

    assert(voltage_apply(NULL, 0, 0, CODE_MAX) != voltage_apply(NULL, 1, 0, CODE_MAX));
    assert(voltage_apply(NULL, 0, 1, CODE_MAX) != voltage_apply(NULL, 1, 1, CODE_MAX));
}

static void test_pending(void)
{
    struct dvm_cal_store store[2] = { 0 };
    for (uint8_t ch = 0; ch < 2; ch++) {
        store[ch].zero_ready = true;
        for (uint8_t gain = 0; gain < 3; gain++) {
            static const uint32_t zeros[] = { 1, MID + 613, CODE_MAX - 1 };
            for (unsigned int z = 0; z < sizeof(zeros) / sizeof(zeros[0]); z++) {
                store[ch].pending_zero_code[gain] = zeros[z];
                assert(voltage_apply(store, ch, gain, zeros[z]) == 0);
                check(store, ch, gain, 0);
                check(store, ch, gain, CODE_MAX);
                for (unsigned int i = 0; i < 10000; i++) {
                    uint32_t code = random_code();
                    check(store, ch, gain, code);
                    assert(voltage_apply(store, 2 + ch, gain, code) == voltage_apply(NULL, 2 + ch, gain, code));
                }
            }
        }
    }

    store[1].pending_zero_code[1] = 1;
    assert(voltage_apply(store, 1, 1, CODE_MAX) == INT32_MAX);
    store[1].pending_zero_code[1] = CODE_MAX - 1;
    assert(voltage_apply(store, 1, 1, 0) == INT32_MIN);
    memset(store, 0, sizeof(store));
    assert(voltage_apply(store, 1, 1, CODE_MAX) == voltage_apply(NULL, 1, 1, CODE_MAX));
}

static void test_external(void)
{
    struct dvm_cal_store store[2] = { 0 };
    full_store(store);
    struct dvm_cal_store before[2];
    memcpy(before, store, sizeof(before));
    for (uint8_t ch = 0; ch < 2; ch++) {
        for (uint8_t gain = 0; gain < 3; gain++) {
            uint32_t zero = store[ch].zero_code[gain];
            uint32_t high = store[ch].reference_code[gain];
            assert(voltage_apply(store, ch, gain, zero) == 0);
            check(store, ch, gain, zero - 1);
            check(store, ch, gain, zero);
            check(store, ch, gain, zero + 1);
            check(store, ch, gain, high - 1);
            check(store, ch, gain, high);
            check(store, ch, gain, high + 1);
            check(store, ch, gain, 0);
            check(store, ch, gain, CODE_MAX);
            for (unsigned int i = 0; i < DVM_CAL_MAX_POINTS; i++) {
                const struct dvm_cal_point* point = &store[ch].points[i];
                if (dvm_get_le32(point->uv) != 0 && point->gain == gain) {
                    uint32_t code = dvm_get_le24(point->code);
                    check(store, ch, gain, code - 1);
                    check(store, ch, gain, code);
                    check(store, ch, gain, code + 1);
                }
            }

            for (unsigned int i = 0; i < 100000; i++) {
                check(store, ch, gain, random_code());
            }

            struct dvm_cal_store no_points[2];
            memcpy(no_points, store, sizeof(no_points));
            memset(no_points[ch].points, 0, sizeof(no_points[ch].points));
            assert(voltage_apply(store, ch, gain, zero - 100) == voltage_apply(no_points, ch, gain, zero - 100));
            assert(voltage_apply(store, ch, gain, high + 100) == voltage_apply(no_points, ch, gain, high + 100));

            /* Pending zero and AZ are not applied again by this module. */

            memcpy(no_points, store, sizeof(no_points));
            no_points[ch].zero_ready = false;
            memset(no_points[ch].az_code, 0, sizeof(no_points[ch].az_code));
            check(no_points, ch, gain, zero + 12345);
            assert(voltage_apply(store, ch, gain, zero + 12345) == voltage_apply(no_points, ch, gain, zero + 12345));
        }
    }

    assert(memcmp(&before, store, sizeof(store)) == 0);

    /* Fill every slot with a single curve, stored in a different order. */

    memset(store[0].points, 0, sizeof(store[0].points));
    uint32_t zero = store[0].zero_code[0];
    uint32_t span = store[0].reference_code[0] - zero;
    for (unsigned int i = 0; i < DVM_CAL_MAX_POINTS; i++) {
        point_set(store, i * 7 % DVM_CAL_MAX_POINTS, 0, 0, zero + span * (i + 1) / (DVM_CAL_MAX_POINTS + 1),
            70000 * (i + 1) + i * i * 500);
        check(store, 0, 0, zero + span * (i + 1) / (DVM_CAL_MAX_POINTS + 1));
    }

    for (unsigned int i = 0; i < 30000; i++) {
        check(store, 0, 0, random_code());
    }
}

static void test_isolation(void)
{
    struct dvm_cal_store store[2] = { 0 };
    full_store(store);
    for (uint8_t ch = 0; ch < 2; ch++) {
        for (uint8_t gain = 0; gain < 3; gain++) {
            struct dvm_cal_store isolated[2];
            memcpy(isolated, store, sizeof(isolated));
            for (unsigned int slot = 0; slot < DVM_CAL_MAX_POINTS; slot++) {
                if (isolated[ch].points[slot].gain != gain) {
                    memset(&isolated[ch].points[slot], 0,
                        sizeof(isolated[ch].points[slot]));
                }
            }

            for (unsigned int i = 0; i < 1000; i++) {
                uint32_t code = random_code();
                assert(voltage_apply(isolated, ch, gain, code) == voltage_apply(store, ch, gain, code));
                /* Internal sources must bypass even a supplied input table. */
                assert(dvm_voltage_apply(&store[ch], ch + 2, gain, code, NULL)
                    == voltage_apply(NULL, ch + 2, gain, code));
            }

            /* Stale points in an inactive gain must not affect fallback. */

            memcpy(isolated, store, sizeof(isolated));
            isolated[ch].valid_gains &= ~(1u << gain);
            check(isolated, ch, gain, MID + 10000);
            isolated[ch].zero_ready = false;
            check(isolated, ch, gain, MID + 10000);
            assert(voltage_apply(isolated, ch, gain, MID + 10000) == voltage_apply(NULL, ch, gain, MID + 10000));

            /* Deleted slots are identified by zero voltage, not ADC code. */

            memcpy(isolated, store, sizeof(isolated));
            for (unsigned int slot = 0; slot < DVM_CAL_MAX_POINTS; slot++) {
                dvm_put_le32(isolated[ch].points[slot].uv, 0);
            }

            for (unsigned int i = 0; i < 1000; i++) {
                check(isolated, ch, gain, random_code());
            }
        }
    }
}

static void test_extremes(void)
{
    struct dvm_cal_store store[2] = { 0 };
    store[0].valid_gains = 1;
    store[0].zero_code[0] = MID;
    store[0].reference_code[0] = MID + 1;
    store[0].reference_uv[0] = 2000001;
    check(store, 0, 0, 0);
    check(store, 0, 0, CODE_MAX);
    check(store, 0, 0, MID - 16);
    check(store, 0, 0, MID + 16);
    assert(voltage_apply(store, 0, 0, 0) == INT32_MIN);
    assert(voltage_apply(store, 0, 0, CODE_MAX) == INT32_MAX);

    store[0].reference_code[0] = MID + (1u << 21);
    assert(voltage_apply(store, 0, 0, MID + 15625) == 1000001);
    assert(voltage_apply(store, 0, 0, MID - 15625) == -1000001);
    check(store, 0, 0, MID + 15625);
    check(store, 0, 0, MID - 15625);

    /* Both signed saturation boundaries, including exactly -32 V. */

    store[0].reference_code[0] = MID + 2000000;
    store[0].reference_uv[0] = 10000000;
    for (uint32_t distance = 6400000 - 2; distance <= 6400000 + 2; distance++) {
        check(store, 0, 0, MID - distance);
        check(store, 0, 0, MID + distance);
    }

    assert(voltage_apply(store, 0, 0, MID - 6400000) == INT32_MIN);
    assert(voltage_apply(store, 0, 0, MID + 6400000) == INT32_MAX);

    /* Random base spans include one-code spans and almost full ADC spans.
     * A one-code interior segment checks steep interpolation separately
     * from the base-only extrapolation on either side of the whole curve.
     */

    for (unsigned int i = 0; i < 50000; i++) {
        uint32_t low = 1 + random_code() % (CODE_MAX - 3);
        uint32_t span = 1 + random_code() % (CODE_MAX - low - 1);
        store[0].zero_code[0] = low;
        store[0].reference_code[0] = low + span;
        store[0].reference_uv[0] = 1800000 + random_code() % 400001;
        memset(store[0].points, 0, sizeof(store[0].points));
        if (span > 3) {
            point_set(store, 7, 0, 0, low + 1, 100000);
            point_set(store, 0, 0, 0, low + 2, 1700000);
            check(store, 0, 0, low + 1);
            check(store, 0, 0, low + 2);
        }

        check(store, 0, 0, random_code());
        check(store, 0, 0, low);
        check(store, 0, 0, low + span);
        check(store, 0, 0, low + span / 2);
    }
}

static void test_means(void)
{
    struct dvm_cal_store store[2] = { 0 };
    full_store(store);
    for (uint8_t ch = 0; ch < 2; ch++) {
        for (uint8_t gain = 0; gain < 3; gain++) {
            int64_t sum = 0;
            double expected = 0;
            uint32_t center = store[ch].zero_code[gain] + 1300000;
            for (unsigned int i = 0; i < 4096; i++) {
                uint32_t code = center + random_code() % 2001 - 1000;
                sum += voltage_apply(store, ch, gain, code);
                expected += reference(store, ch, gain, code) * SCALE;
            }

            assert(fabs((sum - expected) / 4096.0) <= 0.500002);
        }
    }

    /* Final voltage quantization must retain a one-uV step at 10 V. */

    memset(store, 0, sizeof(store));
    store[1].valid_gains = 2;
    store[1].zero_code[1] = 100;
    store[1].reference_code[1] = 10000100;
    store[1].reference_uv[1] = 10000000;
    int32_t high = voltage_apply(store, 1, 1, 10000100);
    int32_t low = voltage_apply(store, 1, 1, 10000099);
    assert(high == 671088640 && high - low == 67);
    check(store, 1, 1, 10000099);
}

static void test_invalid(void)
{
    struct dvm_cal_store store[2] = { 0 };
    const uint32_t bad_codes[] = { CODE_MAX + 1, UINT32_MAX };
    for (unsigned int gain = 3; gain <= UINT8_MAX; gain++) {
        assert(voltage_apply(store, 0, gain, MID) == 0);
        assert(voltage_apply(NULL, UINT8_MAX, gain, MID) == 0);
    }

    for (unsigned int i = 0; i < sizeof(bad_codes) / sizeof(bad_codes[0]); i++) {
        assert(voltage_apply(store, 0, 0, bad_codes[i]) == 0);
    }

    /* Defensive handling is safe even for corrupt, unvalidated snapshots.
     * They are not accepted calibration curves and have no SDK oracle.
     */

    for (unsigned int i = 0; i < 5000; i++) {
        unsigned char* bytes = (unsigned char*)store;
        for (unsigned int j = 0; j < sizeof(store); j++) {
            bytes[j] = random_code();
        }
        /* A bool only has two valid object representations. */
        bytes[offsetof(struct dvm_cal_store, zero_ready)] &= 1;
        bytes[sizeof(store[0]) + offsetof(struct dvm_cal_store, zero_ready)] &= 1;

        (void)voltage_apply(store, i & 1, i % 3, random_code());
    }

    memset(store, 0, sizeof(store));
    store[0].valid_gains = 7;
    store[0].zero_ready = true;
    store[0].pending_zero_code[0] = UINT32_MAX;
    assert(voltage_apply(store, 0, 0, MID) == 0);
    store[0].zero_code[0] = MID;
    store[0].reference_code[0] = MID;
    store[0].reference_uv[0] = 2000000;
    assert(voltage_apply(store, 0, 0, MID) == 0);
    store[0].reference_code[0] = MID + 2000000;
    point_set(store, 0, 0, 0, MID + 1000000, 1800000);
    point_set(store, 1, 0, 0, MID + 1500000, 1000000);
    int32_t actual = voltage_apply(store, 0, 0, MID + 1200000);
    memset(store[0].points, 0, sizeof(store[0].points));
    assert(actual == voltage_apply(store, 0, 0, MID + 1200000));
}

/* Reuse the same segment across rail/extrapolation/interior transitions. */
static void test_segment_cache(void)
{
    struct dvm_cal_store store[2] = { 0 };
    full_store(store);
    for (uint8_t ch = 0; ch < 2; ch++)
        for (uint8_t gain = 0; gain < 3; gain++) {
            struct dvm_voltage_segment segment = { 0 };
            uint32_t zero = store[ch].zero_code[gain];
            uint32_t high = store[ch].reference_code[gain];
            const uint32_t edges[] = { 0, high, high - 1, zero, zero + 1, high / 2,
                zero - 1, CODE_MAX, high - 2, zero + 2 };
            for (unsigned int i = 0; i < sizeof(edges) / sizeof(edges[0]); i++)
                assert(dvm_voltage_apply(&store[ch], ch, gain, edges[i], &segment) == voltage_apply(store, ch, gain, edges[i]));
            for (unsigned int j = 0; j < 20000; j++) {
                uint32_t code = random_code();
                assert(dvm_voltage_apply(&store[ch], ch, gain, code, &segment) == voltage_apply(store, ch, gain, code));
            }
        }
}

int main(void)
{
    test_default();
    test_pending();
    test_external();
    test_isolation();
    test_extremes();
    test_segment_cache();
    test_means();
    test_invalid();
    printf("voltage: %u comparisons PASS; external %.9f LSB, "
           "default %.9f LSB max error\n",
        g_checks, g_external_error,
        g_default_error);
    return 0;
}
