/* External calibration uses one selected channel and preserves the other. */
#include "cal/external.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#define MID 0x800000u
#define MAX 0xffffffu
#define SAMPLES 64u
#define SETTLING 16u
#define TOTAL (SETTLING + SAMPLES)

_Static_assert(sizeof(((struct dvm_cal_stats*)0)->sum) == sizeof(uint64_t),
    "calibration accumulation must be uint64_t");
_Static_assert(sizeof(((struct dvm_cal_stats*)0)->sum_squares) == sizeof(uint64_t),
    "calibration squared accumulation must be uint64_t");

/* Store helpers are a separate unit. Stubs exercise the external caller's
 * arguments, publication timing and error propagation without linking IO.
 * point_result chooses the slot (or error) supplied by the helper.
 */
static int point_result;
static unsigned int point_calls;

int dvm_cal_store_point(struct dvm_cal_store* store, uint8_t gain,
    uint32_t code, uint32_t uv)
{
    assert(gain < 3);
    point_calls++;
    if (point_result < 0)
        return point_result;
    assert(point_result < DVM_CAL_MAX_POINTS);
    assert(store->valid_gains & (1u << gain));
    assert(code > store->zero_code[gain] && code < store->reference_code[gain]);
    assert(uv > 0 && uv < store->reference_uv[gain]);
    struct dvm_cal_point* point = &store->points[point_result];
    for (unsigned int i = 0; i < 3; i++)
        point->code[i] = code >> (8 * i);
    for (unsigned int i = 0; i < 4; i++)
        point->uv[i] = uv >> (8 * i);
    point->gain = gain;
    return point_result;
}

void dvm_cal_store_clear(struct dvm_cal_store* store, uint8_t gain,
    bool inl_only)
{
    assert((gain < 3 || gain == UINT8_MAX) && inl_only);
    for (unsigned int i = 0; i < DVM_CAL_MAX_POINTS; i++) {
        struct dvm_cal_point* point = &store->points[i];
        if (gain == UINT8_MAX || point->gain == gain)
            memset(point, 0, sizeof(*point));
    }
}

static const struct dvm_cal_limits limits[3] = {
    { 2400000, 2500000, 700 },
    { 24000000, 25000000, 700 },
    { 240000, 250000, 700 },
};

static int feed(struct dvm_cal_job* job, uint32_t code)
{
    for (unsigned int i = 0; i < TOTAL; i++) {
        int ret = dvm_cal_external_consume(job, job->channel, code + (i < SETTLING ? 4096 : 0));
        if (i == TOTAL - 1)
            return ret;
        assert(ret == DVM_CAL_COLLECTING);
    }
    return 0;
}

static void check_failed(const struct dvm_cal_job* job,
    enum dvm_cal_reason reason, uint8_t ch, uint8_t gain)
{
    assert(job->phase == DVM_CAL_PHASE_FAILED);
    assert(job->report.reason == reason);
    assert(job->report.context == ((1u << ch) | (gain << 2)));
    assert((job->report.context & 0xf0) == 0);
    assert(job->step.gain == UINT8_MAX);
}

static void check_other_gains(const struct dvm_cal_store* got,
    const struct dvm_cal_store* want,
    uint8_t gain)
{
    assert(!memcmp(got->pending_zero_code, want->pending_zero_code,
        sizeof(got->pending_zero_code)));
    for (uint8_t g = 0; g < 3; g++) {
        if (g == gain)
            continue;
        assert((got->valid_gains & (1u << g)) == (want->valid_gains & (1u << g)));
        assert(got->zero_code[g] == want->zero_code[g]);
        assert(got->reference_code[g] == want->reference_code[g]);
        assert(got->az_code[g] == want->az_code[g]);
        assert(got->reference_uv[g] == want->reference_uv[g]);
    }
}

static void check_rounds(void)
{
    const uint32_t refs[2][3] = { { 2000000, 10000000, 199998 },
        { 2000009, 9990012, 200001 } };
    const uint8_t order[] = { DVM_WIRE_GAIN_X0P1, DVM_WIRE_GAIN_X1, DVM_WIRE_GAIN_X10 };
    struct dvm_cal_store banks[2] = { 0 };
    struct dvm_cal_job job;

    for (unsigned int round = 0; round < 3; round++) {
        for (uint8_t ch = 0; ch < 2; ch++) {
            struct dvm_cal_store active = banks[ch];
            struct dvm_cal_store before = active;
            if (round == 0) {
                assert(dvm_cal_external_begin(&job, &active, limits, ch, refs[ch][0], UINT8_MAX) == DVM_CAL_REJECTED);
                check_failed(&job, DVM_CAL_ZERO_REQUIRED, ch, DVM_WIRE_GAIN_X1);
            }
            assert(dvm_cal_external_begin(&job, &active, limits, ch, 0, UINT8_MAX) == DVM_CAL_NEXT_STEP);
            for (unsigned int step = 0; step < 3; step++) {
                assert(job.step.gain == order[step]);
                assert(!job.step.ground);
                assert(feed(&job, MID + 100 + ch + round * 20 + step) == (step < 2 ? DVM_CAL_NEXT_STEP : DVM_CAL_READY_TO_SAVE));
            }
            assert(job.candidate.zero_ready == (true));

            assert(!memcmp(job.candidate.zero_code, before.zero_code, sizeof(before.zero_code)));
            assert(!memcmp(job.candidate.reference_code, before.reference_code,
                sizeof(before.reference_code)));
            assert(!memcmp(job.candidate.az_code, before.az_code, sizeof(before.az_code)));
            assert(!memcmp(job.candidate.reference_uv, before.reference_uv,
                sizeof(before.reference_uv)));
            active = job.candidate;

            for (uint8_t g = 0; g < 3; g++) {
                uint32_t ref = refs[ch][g] - round * 7;
                uint32_t code = MID + (uint64_t)ref * MID / limits[g].full_uv_min + round * 11;
                before = active;
                assert(dvm_cal_external_begin(&job, &active, limits, ch, ref, UINT8_MAX) == DVM_CAL_NEXT_STEP);
                assert(job.step.gain == g);
                assert(feed(&job, code) == DVM_CAL_NEXT_STEP);
                assert(!memcmp(&active, &before, sizeof(active)));
                assert(!memcmp(&job.candidate, &active, sizeof(active)));
                assert(feed(&job, code + 1) == DVM_CAL_NEXT_STEP);
                assert(!memcmp(&job.candidate, &active, sizeof(active)));
                assert(job.step.ground);
                assert(feed(&job, MID + 40) == DVM_CAL_READY_TO_SAVE);
                assert(job.report.reason == DVM_CAL_OK);
                assert(job.report.raw_code[ch] == (int32_t)code);
                assert(job.report.raw_code[ch ^ 1] == INT32_MIN);
                assert(job.candidate.reference_uv[g] == ref);
                assert(job.candidate.valid_gains == (active.valid_gains | (1u << g)));
                assert(job.candidate.zero_code[g] == active.pending_zero_code[g]);

                check_other_gains(&job.candidate, &active, g);
                active = job.candidate;
            }
            banks[ch] = active;
        }
    }
    struct dvm_cal_store active = banks[0];
    /* Re-zeroing stages new offsets without changing existing active pairs. */
    assert(dvm_cal_external_begin(&job, &active, limits, 0, 0, UINT8_MAX) == DVM_CAL_NEXT_STEP);
    for (unsigned int step = 0; step < 3; step++)
        assert(feed(&job, MID - 100) == (step < 2 ? DVM_CAL_NEXT_STEP : DVM_CAL_READY_TO_SAVE));
    assert(!memcmp(job.candidate.zero_code, active.zero_code, sizeof(active.zero_code)));
    assert(!memcmp(job.candidate.reference_code, active.reference_code, sizeof(active.reference_code)));
}

static void check_rejections(void)
{
    struct dvm_cal_store active = { .zero_ready = 1 };
    struct dvm_cal_job job = { 0 };
    const uint32_t valid[] = { 0, 1, 179999, 180000, 199998, 220000, 220001,
        1799999, 1800000, 2200000, 2200001, 8999999,
        9000000, 10000000 };
    const uint32_t invalid[] = { 10000001, UINT32_MAX };
    for (unsigned int i = 0; i < sizeof(valid) / sizeof(valid[0]); i++)
        assert(dvm_external_cal_valid(valid[i]));
    for (unsigned int i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++)
        assert(!dvm_external_cal_valid(invalid[i]));
    for (unsigned int g = 0; g < 3; g++)
        active.pending_zero_code[g] = MID;
    assert(dvm_cal_external_begin(&job, &active, limits, 2, 0, UINT8_MAX) == DVM_CAL_REJECTED);
    assert(job.report.reason == DVM_CAL_INVALID_REFERENCE);
    active.zero_ready = false;
    assert(dvm_cal_external_begin(&job, &active, limits, 1, 2000000, UINT8_MAX) == DVM_CAL_REJECTED);
    check_failed(&job, DVM_CAL_ZERO_REQUIRED, 1, DVM_WIRE_GAIN_X1);
    active.zero_ready = true;
    assert(dvm_cal_external_begin(&job, &active, limits, 0, 10000001, UINT8_MAX) == DVM_CAL_REJECTED);
    assert(job.report.reason == DVM_CAL_INVALID_REFERENCE);
    assert(job.report.context == 0);
    assert(dvm_cal_external_begin(&job, NULL, limits, 0, 0, UINT8_MAX) == DVM_CAL_REJECTED);
    assert(job.report.reason == DVM_CAL_STORAGE_ERROR);
    assert(job.report.context == 0);
    assert(dvm_cal_external_begin(&job, &active, limits, 0, 0, UINT8_MAX) == DVM_CAL_NEXT_STEP);
    assert(feed(&job, MID + 700) == DVM_CAL_NEXT_STEP);
    assert(dvm_cal_external_begin(&job, &active, limits, 0, 0, UINT8_MAX) == DVM_CAL_NEXT_STEP);
    assert(feed(&job, MID + 701) == DVM_CAL_REJECTED);
    assert(job.report.reason == DVM_CAL_INPUT_MISMATCH);

    const uint32_t code = 0xe80000;
    assert(dvm_cal_external_begin(&job, &active, limits, 0, 199998, UINT8_MAX) == DVM_CAL_NEXT_STEP);
    assert(feed(&job, MID) == DVM_CAL_REJECTED);
    assert(job.report.reason == DVM_CAL_INPUT_MISMATCH);
    assert(dvm_cal_external_begin(&job, &active, limits, 0, 199998, UINT8_MAX) == DVM_CAL_NEXT_STEP);
    assert(feed(&job, code) == DVM_CAL_NEXT_STEP);
    assert(feed(&job, code + 1000) == DVM_CAL_REJECTED);
    assert(job.report.reason == DVM_CAL_INVALID_COEFFICIENT);
    /* A quiet but nonzero internal ground must not become the AZ baseline. */
    assert(dvm_cal_external_begin(&job, &active, limits, 0, 199998, UINT8_MAX) == DVM_CAL_NEXT_STEP);
    assert(feed(&job, code) == DVM_CAL_NEXT_STEP);
    assert(feed(&job, code) == DVM_CAL_NEXT_STEP);
    assert(feed(&job, MID + 701) == DVM_CAL_REJECTED);
    assert(job.report.reason == DVM_CAL_INPUT_MISMATCH);
    assert(!memcmp(&active, &job.candidate, sizeof(active)));
    assert(dvm_cal_external_begin(&job, &active, limits, 0, 199998, UINT8_MAX) == DVM_CAL_NEXT_STEP);
    for (unsigned int i = 0; i < TOTAL; i++)
        assert(dvm_cal_external_consume(&job, 0, code + (i % 2) * 500) == (i + 1 == TOTAL ? DVM_CAL_REJECTED : DVM_CAL_COLLECTING));
    assert(job.report.reason == DVM_CAL_UNSTABLE);
    assert(dvm_cal_external_begin(&job, &active, limits, 0, 199998, UINT8_MAX) == DVM_CAL_NEXT_STEP);
    assert(dvm_cal_external_consume(&job, 0, 0xffffff) == DVM_CAL_REJECTED);
    assert(job.report.reason == DVM_CAL_ADC_ERROR);
    assert(dvm_cal_external_begin(&job, &active, limits, 0, 199998, UINT8_MAX) == DVM_CAL_NEXT_STEP);
    assert(dvm_cal_external_consume(&job, 1, code) == DVM_CAL_REJECTED);
    assert(job.report.reason == DVM_CAL_ADC_ERROR && job.report.raw_code[1] == INT32_MIN);
    dvm_cal_external_fail(&job, DVM_CAL_STORAGE_ERROR);
    assert(job.report.reason == DVM_CAL_ADC_ERROR);
    dvm_cal_external_fail(NULL, DVM_CAL_ADC_ERROR);
}

static void check_begin_context(void)
{
    struct dvm_cal_store active = { 0 };
    struct dvm_cal_job job;
    const uint32_t refs[] = { 2000000, 10000000, 200000 };
    const uint32_t invalid[] = { 10000001, UINT32_MAX };

    for (uint8_t ch = 0; ch < 2; ch++) {
        active.zero_ready = false;
        for (uint8_t gain = 0; gain < 3; gain++) {
            assert(dvm_cal_external_begin(&job, &active, limits, ch, refs[gain], UINT8_MAX) == DVM_CAL_REJECTED);
            check_failed(&job, DVM_CAL_ZERO_REQUIRED, ch, gain);
            assert(job.report.raw_code[0] == INT32_MIN && job.report.raw_code[1] == INT32_MIN);
        }
        for (unsigned int i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
            assert(dvm_cal_external_begin(&job, &active, limits, ch, invalid[i], UINT8_MAX) == DVM_CAL_REJECTED);
            assert(job.report.reason == DVM_CAL_INVALID_REFERENCE && job.report.context == 0);
        }
    }
}

static void check_voltage_and_verify(void)
{
    const uint32_t refs[] = { 2000000, 10000000, 200000 };
    struct dvm_cal_store active = { .zero_ready = true };
    struct dvm_cal_job job;
    for (uint8_t ch = 0; ch < 2; ch++) {
        for (uint8_t gain = 0; gain < 3; gain++) {
            active.pending_zero_code[gain] = MID;
            uint32_t code = MID + (uint64_t)refs[gain] * MID / limits[gain].full_uv_min;
            uint32_t tolerance = (uint64_t)(code - MID) * 5 / 1000000 + 1;

            /* A quiet but wrong external voltage is not a stable calibration. */
            assert(dvm_cal_external_begin(&job, &active, limits, ch, refs[gain], UINT8_MAX) == DVM_CAL_NEXT_STEP);
            assert(feed(&job, MID + (code - MID) / 2) == DVM_CAL_REJECTED);
            check_failed(&job, DVM_CAL_INPUT_MISMATCH, ch, gain);
            for (int sign = -1; sign <= 1; sign += 2) {
                assert(dvm_cal_external_begin(&job, &active, limits, ch, refs[gain], UINT8_MAX) == DVM_CAL_NEXT_STEP);
                assert(feed(&job, code) == DVM_CAL_NEXT_STEP);
                assert(feed(&job, code + sign * (int32_t)(tolerance + 1)) == DVM_CAL_REJECTED);
                check_failed(&job, DVM_CAL_INVALID_COEFFICIENT, ch, gain);
                assert(!memcmp(&job.candidate, &active, sizeof(active)));
            }

            /* ADC data gaps belong to the handler: it explicitly fails the job,
             * rather than letting an incomplete average authorize a save.
             */
            assert(dvm_cal_external_begin(&job, &active, limits, ch, refs[gain], UINT8_MAX) == DVM_CAL_NEXT_STEP);
            for (unsigned int i = 0; i < TOTAL - 1; i++)
                assert(dvm_cal_external_consume(&job, ch, code) == DVM_CAL_COLLECTING);
            assert(job.stats.count == TOTAL - 1);
            dvm_cal_external_fail(&job, DVM_CAL_ADC_ERROR);
            assert(job.report.reason == DVM_CAL_ADC_ERROR);
            assert(dvm_cal_external_consume(&job, ch, code) == DVM_CAL_REJECTED);
            assert(!memcmp(&job.candidate, &active, sizeof(active)));
        }
    }
}

static void check_quantization(void)
{
    /* Vary the candidate slope, not just the absolute raw-code difference.
     * A sub-code 5 ppm allowance gets exactly one code of quantization;
     * an exact 200000-code boundary adds another whole code.
     */
    const uint32_t spans[] = { MID / 10000 + 1, 199999, 200000,
        5999999, 6000000, 6000001 };
    const uint32_t code = MID + 2000000ull * MID / limits[0].full_uv_min;
    struct dvm_cal_store active = { .zero_ready = 1 };
    struct dvm_cal_job job;

    for (unsigned int i = 0; i < sizeof(spans) / sizeof(spans[0]); i++) {
        active.pending_zero_code[0] = code - spans[i];
        uint32_t allowed = (uint64_t)spans[i] * 5 / 1000000 + 1;
        for (int sign = -1; sign <= 1; sign += 2) {
            for (unsigned int extra = 0; extra < 2; extra++) {
                assert(dvm_cal_external_begin(&job, &active, limits, 0, 2000000, UINT8_MAX) == DVM_CAL_NEXT_STEP);
                assert(feed(&job, code) == DVM_CAL_NEXT_STEP);
                assert(feed(&job, code + sign * (int32_t)(allowed + extra)) == (extra ? DVM_CAL_REJECTED : DVM_CAL_NEXT_STEP));
                assert(!memcmp(&job.candidate, &active, sizeof(active)));
                if (extra) {
                    check_failed(&job, DVM_CAL_INVALID_COEFFICIENT, 0, 0);
                } else {
                    assert(feed(&job, MID) == DVM_CAL_READY_TO_SAVE);
                    assert(job.candidate.reference_code[0] == code);
                    assert(job.candidate.zero_code[0] == active.pending_zero_code[0]);
                }
            }
        }
    }

    const int32_t degenerate[] = { -1, 0, MID / 10000 };
    for (unsigned int i = 0; i < sizeof(degenerate) / sizeof(degenerate[0]); i++) {
        active.pending_zero_code[0] = code - degenerate[i];
        assert(dvm_cal_external_begin(&job, &active, limits, 0, 2000000, UINT8_MAX) == DVM_CAL_NEXT_STEP);
        assert(feed(&job, code) == DVM_CAL_REJECTED);
        check_failed(&job, DVM_CAL_INVALID_COEFFICIENT, 0, 0);
    }
}

static int feed_noise(struct dvm_cal_job* job, uint32_t code, uint32_t width)
{
    int ret = DVM_CAL_COLLECTING;
    for (unsigned int i = 0; i < TOTAL; i++) {
        uint32_t sample = i < SETTLING ? code + 4096 : code - width / 2 + ((i - SETTLING) % 2) * width;
        ret = dvm_cal_external_consume(job, job->channel, sample);
        if (i + 1 < TOTAL)
            assert(ret == DVM_CAL_COLLECTING);
    }
    return ret;
}

static void check_noise(void)
{
    struct dvm_cal_store active = { .zero_ready = 1 };
    struct dvm_cal_job job;
    const uint32_t code = 0xe80000;
    const uint32_t noise_limit = MID / 20000;
    const uint32_t mean_limit_width = 132; /* 66/sqrt(63) < MID/1e6. */
    active.pending_zero_code[2] = MID;

    assert(dvm_cal_external_begin(&job, &active, limits, 0, 199998, UINT8_MAX) == DVM_CAL_NEXT_STEP);
    assert(feed_noise(&job, code, mean_limit_width) == DVM_CAL_NEXT_STEP);
    assert(feed_noise(&job, code, mean_limit_width) == DVM_CAL_NEXT_STEP);
    assert(feed_noise(&job, MID, mean_limit_width) == DVM_CAL_READY_TO_SAVE);
    assert(job.report.reason == DVM_CAL_OK);

    for (unsigned int phase = 0; phase < 3; phase++) {
        const uint32_t widths[] = { 134, noise_limit, noise_limit + 1 };
        for (unsigned int i = 0; i < sizeof(widths) / sizeof(widths[0]); i++) {
            assert(dvm_cal_external_begin(&job, &active, limits, 0, 199998, UINT8_MAX) == DVM_CAL_NEXT_STEP);
            for (unsigned int p = 0; p < phase; p++)
                assert(feed(&job, code) == DVM_CAL_NEXT_STEP);
            assert(feed_noise(&job, phase == 2 ? MID : code, widths[i]) == DVM_CAL_REJECTED);
            check_failed(&job, DVM_CAL_UNSTABLE, 0, 2);
            assert(!memcmp(&job.candidate, &active, sizeof(active)));
        }
    }

    /* Passing the 50 ppm span noise gate does not grant 5 ppm precision:
     * even an identical noise distribution fails if its mean has drifted.
     */
    assert(dvm_cal_external_begin(&job, &active, limits, 0, 199998, UINT8_MAX) == DVM_CAL_NEXT_STEP);
    assert(feed_noise(&job, code, mean_limit_width) == DVM_CAL_NEXT_STEP);
    assert(feed_noise(&job, code + 100, mean_limit_width) == DVM_CAL_REJECTED);
    check_failed(&job, DVM_CAL_INVALID_COEFFICIENT, 0, 2);

    /* A single 419-code excursion passes both gates, but 420 exceeds the
     * original range gate even though its mean uncertainty is below 1 ppm.
     */
    for (unsigned int width = noise_limit; width <= noise_limit + 1; width++) {
        assert(dvm_cal_external_begin(&job, &active, limits, 0, 0, UINT8_MAX) == DVM_CAL_NEXT_STEP);
        for (unsigned int i = 0; i < TOTAL; i++) {
            int ret = dvm_cal_external_consume(&job, 0, MID + (i == TOTAL - 1 ? width : 0));
            assert(ret == (i + 1 < TOTAL ? DVM_CAL_COLLECTING : width == noise_limit ? DVM_CAL_NEXT_STEP
                                                                                     : DVM_CAL_REJECTED));
        }
    }

    /* Every zero gain must also reject large uncertainty; no failed zero
     * sweep may be published, even when earlier pending steps completed.
     */
    const uint8_t order[] = { DVM_WIRE_GAIN_X0P1, DVM_WIRE_GAIN_X1, DVM_WIRE_GAIN_X10 };
    for (unsigned int phase = 0; phase < 3; phase++) {
        assert(dvm_cal_external_begin(&job, &active, limits, 0, 0, UINT8_MAX) == DVM_CAL_NEXT_STEP);
        for (unsigned int p = 0; p < phase; p++)
            assert(feed(&job, MID) == DVM_CAL_NEXT_STEP);
        assert(feed_noise(&job, MID, 134) == DVM_CAL_REJECTED);
        check_failed(&job, DVM_CAL_UNSTABLE, 0, order[phase]);
        assert(job.candidate.zero_ready == active.zero_ready);
        assert(!memcmp(job.candidate.zero_code, active.zero_code, sizeof(active.zero_code)));
        assert(!memcmp(job.candidate.points, active.points, sizeof(active.points)));
    }
}

static void check_accumulation(void)
{
    struct dvm_cal_store active = { .zero_ready = 1 };
    struct dvm_cal_job job;
    struct dvm_cal_limits wide[3];
    memcpy(wide, limits, sizeof(wide));
    wide[0].full_uv_min = 2000000;
    wide[0].full_uv_max = 2000001;
    active.pending_zero_code[0] = MID;

    assert(dvm_cal_external_begin(&job, &active, wide, 0, 2000000, UINT8_MAX) == DVM_CAL_NEXT_STEP);
    for (unsigned int i = 0; i < TOTAL; i++) {
        uint32_t sample = i < SETTLING ? 1 : MAX - 1;
        assert(dvm_cal_external_consume(&job, 0, sample) == (i + 1 == TOTAL ? DVM_CAL_NEXT_STEP : DVM_CAL_COLLECTING));
        if (i < SETTLING) {
            assert(job.stats.sum == 0);
            assert(job.stats.sum_squares == 0);
        } else if (i + 1 < TOTAL) {
            assert(job.stats.sum == (uint64_t)(i + 1 - SETTLING) * (MAX - 1));
            assert(job.stats.sum_squares == (uint64_t)(i + 1 - SETTLING) * (MAX - 1) * (MAX - 1));
            assert(job.stats.count == i + 1);
        }
    }
    assert(job.reference_code == MAX - 1);
    assert(job.stats.count == 0 && job.stats.sum == 0);
    for (unsigned int i = 0; i < TOTAL; i++)
        assert(dvm_cal_external_consume(&job, 0, MAX - 1) == (i + 1 == TOTAL ? DVM_CAL_NEXT_STEP : DVM_CAL_COLLECTING));
    assert(feed(&job, MID) == DVM_CAL_READY_TO_SAVE);
    assert(job.stats.sum == (uint64_t)MID * SAMPLES && job.stats.count == TOTAL);
    assert(job.stats.sum_squares == (uint64_t)MID * MID * SAMPLES);
    uint64_t sum = job.stats.sum;
    for (unsigned int i = 0; i < 300; i++)
        assert(dvm_cal_external_consume(&job, 0, MID) == DVM_CAL_READY_TO_SAVE);
    assert(job.stats.count == TOTAL && job.stats.sum == sum);

    /* Round half a mean code up, below it down; settling is not averaged. */
    for (unsigned int upper = 31; upper <= 32; upper++) {
        assert(dvm_cal_external_begin(&job, &active, limits, 0, 0, UINT8_MAX) == DVM_CAL_NEXT_STEP);
        for (unsigned int i = 0; i < TOTAL; i++) {
            uint32_t sample = i < SETTLING ? MAX - 1 : MID + (i - SETTLING < upper);
            assert(dvm_cal_external_consume(&job, 0, sample) == (i + 1 == TOTAL ? DVM_CAL_NEXT_STEP : DVM_CAL_COLLECTING));
        }
        assert(job.candidate.pending_zero_code[DVM_WIRE_GAIN_X0P1] == MID + (upper == 32));
    }
}

static void check_invalid_samples(void)
{
    const uint32_t invalid[] = { 0, MAX, MAX + 1, UINT32_MAX };
    struct dvm_cal_store active = { .zero_ready = true };
    struct dvm_cal_job job;
    for (uint8_t ch = 0; ch < 2; ch++) {
        active.pending_zero_code[2] = MID;
        for (unsigned int phase = 0; phase < 4; phase++) {
            for (unsigned int i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
                assert(dvm_cal_external_begin(&job, &active, limits, ch, 199998, UINT8_MAX) == DVM_CAL_NEXT_STEP);
                for (unsigned int p = 0; p < phase; p++)
                    assert(feed(&job, p == 2 ? MID : 0xe80000) == (p == 2 ? DVM_CAL_READY_TO_SAVE : DVM_CAL_NEXT_STEP));
                assert(dvm_cal_external_consume(&job, ch, invalid[i]) == DVM_CAL_REJECTED);
                check_failed(&job, DVM_CAL_ADC_ERROR, ch, 2);
                assert(job.report.raw_code[ch ^ 1] == INT32_MIN);
                if (invalid[i] <= MAX)
                    assert(job.report.raw_code[ch] == (int32_t)invalid[i]);
            }
            const uint8_t others[] = { ch ^ 1, 2, UINT8_MAX };
            for (unsigned int i = 0; i < sizeof(others); i++) {
                assert(dvm_cal_external_begin(&job, &active, limits, ch, 199998, UINT8_MAX) == DVM_CAL_NEXT_STEP);
                for (unsigned int p = 0; p < phase; p++)
                    assert(feed(&job, p == 2 ? MID : 0xe80000) == (p == 2 ? DVM_CAL_READY_TO_SAVE : DVM_CAL_NEXT_STEP));
                assert(dvm_cal_external_consume(&job, others[i], 0xe80000) == DVM_CAL_REJECTED);
                check_failed(&job, DVM_CAL_ADC_ERROR, ch, 2);
                assert(job.report.raw_code[ch ^ 1] == INT32_MIN);
            }
        }
    }

    assert(dvm_cal_external_begin(&job, &active, limits, 1, 0, UINT8_MAX) == DVM_CAL_NEXT_STEP);
    for (unsigned int step = 0; step < 3; step++)
        assert(feed(&job, MID) == (step < 2 ? DVM_CAL_NEXT_STEP : DVM_CAL_READY_TO_SAVE));
    assert(dvm_cal_external_consume(&job, 1, MAX) == DVM_CAL_REJECTED);
    check_failed(&job, DVM_CAL_ADC_ERROR, 1, DVM_WIRE_GAIN_X10);
}

static struct dvm_cal_store base_store(void)
{
    const uint32_t refs[] = { 2000000, 10000000, 200000 };
    struct dvm_cal_store active = { .zero_ready = true, .valid_gains = 7 };
    for (uint8_t ch = 0; ch < 2; ch++) {
        for (uint8_t g = 0; g < 3; g++) {
            active.pending_zero_code[g] = MID + 3000;
            active.zero_code[g] = MID;
            active.az_code[g] = MID + 10;
            active.reference_uv[g] = refs[g];
            active.reference_code[g] = MID + (uint64_t)refs[g] * MID / limits[g].full_uv_min;
            struct dvm_cal_point* point = &active.points[g];
            uint32_t code = MID + (active.reference_code[g] - MID) / 2;
            for (unsigned int i = 0; i < 3; i++)
                point->code[i] = code >> (8 * i);
            for (unsigned int i = 0; i < 4; i++)
                point->uv[i] = (refs[g] / 2) >> (8 * i);
            point->gain = g;
        }
    }
    return active;
}

static void check_gain_selection(void)
{
    const struct {
        uint32_t uv;
        uint8_t gain;
        bool multipoint;
    } cases[] = {
        { 1, 2, true },
        { 100000, 2, true },
        { 179999, 2, true },
        { 180000, 2, false },
        { 200000, 2, false },
        { 220000, 2, false },
        { 220001, 0, true },
        { 1000000, 0, true },
        { 1799999, 0, true },
        { 1800000, 0, false },
        { 2000000, 0, false },
        { 2200000, 0, false },
        { 2200001, 1, true },
        { 5000000, 1, true },
        { 8999999, 1, true },
        { 9000000, 1, false },
        { 10000000, 1, false },
    };
    struct dvm_cal_store active = base_store();
    struct dvm_cal_job job;
    for (uint8_t ch = 0; ch < 2; ch++) {
        for (unsigned int i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            assert(dvm_cal_external_begin(&job, &active, limits, ch, cases[i].uv, UINT8_MAX) == DVM_CAL_NEXT_STEP);
            assert(job.resolved_gain == cases[i].gain && job.step.gain == cases[i].gain);
            assert(job.multipoint == cases[i].multipoint && !job.step.ground);
            struct dvm_cal_job wrapped = job;
            assert(dvm_cal_external_begin(&job, &active, limits, ch, cases[i].uv,
                       UINT8_MAX)
                == DVM_CAL_NEXT_STEP);
            assert(!memcmp(&job, &wrapped, sizeof(job)));
            for (uint8_t g = 0; g < 3; g++) {
                assert(dvm_cal_external_begin(&job, &active, limits, ch, cases[i].uv, g) == DVM_CAL_NEXT_STEP);
                assert(job.resolved_gain == g && job.step.gain == g);
                assert(job.multipoint == !dvm_cal_reference_matches_gain(cases[i].uv, g));
            }
        }
        const uint8_t invalid_gains[] = { 3, 42, 254 };
        for (unsigned int i = 0; i < sizeof(invalid_gains); i++) {
            assert(dvm_cal_external_begin(&job, &active, limits, ch, 100000,
                       invalid_gains[i])
                == DVM_CAL_REJECTED);
            assert(job.report.reason == DVM_CAL_INVALID_REFERENCE && job.report.context == 0);
        }
    }
}

static void check_multipoint_requirements(void)
{
    const uint32_t uv[] = { 1000000, 5000000, 100000 };
    struct dvm_cal_job job;
    for (uint8_t ch = 0; ch < 2; ch++) {
        for (uint8_t g = 0; g < 3; g++) {
            struct dvm_cal_store active = base_store();
            active.zero_ready = false;
            assert(dvm_cal_external_begin(&job, &active, limits, ch, uv[g], g) == DVM_CAL_NEXT_STEP);
            assert(job.multipoint);
            active.valid_gains &= ~(1u << g);
            assert(dvm_cal_external_begin(&job, &active, limits, ch, uv[g], g) == DVM_CAL_REJECTED);
            check_failed(&job, DVM_CAL_ZERO_REQUIRED, ch, g);
            active.zero_ready = true;
            assert(dvm_cal_external_begin(&job, &active, limits, ch, uv[g], g) == DVM_CAL_REJECTED);
            check_failed(&job, DVM_CAL_INVALID_COEFFICIENT, ch, g);
            for (unsigned int corrupt = 0; corrupt < 7; corrupt++) {
                active = base_store();
                switch (corrupt) {
                case 0:
                    active.zero_code[g] = 0;
                    break;
                case 1:
                    active.zero_code[g] = MAX;
                    break;
                case 2:
                    active.reference_code[g] = MAX;
                    break;
                case 3:
                    active.reference_code[g] = MID;
                    break;
                case 4:
                    active.reference_code[g] = MID - 1;
                    break;
                case 5:
                    active.reference_code[g] = MID + MID / 10000;
                    break;
                case 6:
                    active.reference_uv[g] = uv[g];
                    break;
                }
                assert(dvm_cal_external_begin(&job, &active, limits, ch, uv[g], g) == DVM_CAL_REJECTED);
                check_failed(&job, DVM_CAL_INVALID_COEFFICIENT, ch, g);
            }
        }
    }
}

static void check_multipoint(void)
{
    const uint32_t uv[] = { 1000000, 5000000, 100000 };
    const int errors[] = { -EINVAL, -ERANGE, -ENOSPC };
    struct dvm_cal_job job;
    for (uint8_t ch = 0; ch < 2; ch++) {
        for (uint8_t g = 0; g < 3; g++) {
            struct dvm_cal_store active = base_store();
            active.zero_ready = false;
            for (unsigned int round = 0; round < 3; round++) {
                uint32_t voltage = uv[g] - round * 10;
                uint32_t code = MID + (uint64_t)voltage * MID / limits[g].full_uv_min;
                point_result = 6; /* The helper replaces the close slot. */
                point_calls = 0;
                assert(dvm_cal_external_begin(&job, &active, limits, ch, voltage, g) == DVM_CAL_NEXT_STEP);
                assert(job.multipoint && !job.step.ground);
                assert(feed_noise(&job, code, round == 1 ? 132 : 0) == DVM_CAL_NEXT_STEP);
                assert(point_calls == 0 && !memcmp(&job.candidate, &active, sizeof(active)));
                assert(!job.step.ground && job.phase == DVM_CAL_PHASE_VERIFY);
                assert(feed_noise(&job, code, round == 2 ? 132 : 0) == DVM_CAL_READY_TO_SAVE);
                assert(point_calls == 1);
                assert(job.phase == DVM_CAL_PHASE_READY && !job.step.ground);
                assert(job.report.raw_code[ch] == (int32_t)code && job.report.reason == DVM_CAL_OK);
                struct dvm_cal_store expected = active;
                expected.points[6] = job.candidate.points[6];
                assert(!memcmp(&job.candidate, &expected, sizeof(expected)));
                assert(dvm_cal_external_consume(&job, ch, code) == DVM_CAL_READY_TO_SAVE && point_calls == 1);
                active = job.candidate;
            }
            uint32_t code = MID + (uint64_t)uv[g] * MID / limits[g].full_uv_min;
            for (unsigned int i = 0; i < sizeof(errors) / sizeof(errors[0]); i++) {
                point_result = errors[i];
                point_calls = 0;
                assert(dvm_cal_external_begin(&job, &active, limits, ch, uv[g], g) == DVM_CAL_NEXT_STEP);
                assert(feed(&job, code) == DVM_CAL_NEXT_STEP);
                assert(feed(&job, code) == DVM_CAL_REJECTED);
                check_failed(&job, DVM_CAL_INVALID_COEFFICIENT, ch, g);
                assert(point_calls == 1 && !memcmp(&job.candidate, &active, sizeof(active)));
            }
            point_result = 6;
            for (unsigned int phase = 0; phase < 2; phase++) {
                const uint32_t widths[] = { 134, 419, 420 };
                for (unsigned int i = 0; i < sizeof(widths) / sizeof(widths[0]); i++) {
                    point_calls = 0;
                    assert(dvm_cal_external_begin(&job, &active, limits, ch, uv[g], g) == DVM_CAL_NEXT_STEP);
                    if (phase)
                        assert(feed(&job, code) == DVM_CAL_NEXT_STEP);
                    assert(feed_noise(&job, code, widths[i]) == DVM_CAL_REJECTED);
                    check_failed(&job, DVM_CAL_UNSTABLE, ch, g);
                    assert(point_calls == 0 && !memcmp(&job.candidate, &active, sizeof(active)));
                }
            }
            point_calls = 0;
            assert(dvm_cal_external_begin(&job, &active, limits, ch, uv[g], g) == DVM_CAL_NEXT_STEP);
            assert(feed(&job, code) == DVM_CAL_NEXT_STEP);
            uint32_t drift = (uint64_t)(code - MID) * 5 / 1000000 + 2;
            assert(feed(&job, code + drift) == DVM_CAL_REJECTED);
            check_failed(&job, DVM_CAL_INVALID_COEFFICIENT, ch, g);
            assert(point_calls == 0 && !memcmp(&job.candidate, &active, sizeof(active)));
            assert(dvm_cal_external_begin(&job, &active, limits, ch, uv[g], g) == DVM_CAL_NEXT_STEP);
            assert(feed(&job, MID) == DVM_CAL_REJECTED);
            check_failed(&job, DVM_CAL_INPUT_MISMATCH, ch, g);

            /* READY failures retain the explicitly selected, non-nominal gain. */
            for (unsigned int invalid = 0; invalid < 2; invalid++) {
                assert(dvm_cal_external_begin(&job, &active, limits, ch, uv[g], g) == DVM_CAL_NEXT_STEP);
                assert(feed(&job, code) == DVM_CAL_NEXT_STEP);
                assert(feed(&job, code) == DVM_CAL_READY_TO_SAVE);
                assert(dvm_cal_external_consume(&job, invalid ? ch ^ 1 : ch,
                           invalid ? code : MAX)
                    == DVM_CAL_REJECTED);
                check_failed(&job, DVM_CAL_ADC_ERROR, ch, g);
            }
        }
    }

    /* A valid base can enhance an interior code close to zero; it is not a
     * new two-point slope, so the base's minimum-reference span is not used.
     */
    struct dvm_cal_store active = base_store();
    point_result = 6;
    assert(dvm_cal_external_begin(&job, &active, limits, 0, 1, UINT8_MAX) == DVM_CAL_NEXT_STEP);
    assert(feed(&job, MID + 3) == DVM_CAL_NEXT_STEP);
    assert(feed(&job, MID + 3) == DVM_CAL_READY_TO_SAVE);
}

static void check_curve_invalidation(void)
{
    struct dvm_cal_store active = base_store();
    struct dvm_cal_job job;
    for (uint8_t ch = 0; ch < 2; ch++) {
        for (uint8_t g = 0; g < 3; g++) {
            uint32_t uv = active.reference_uv[g];
            uint32_t code = active.reference_code[g];
            assert(dvm_cal_external_begin(&job, &active, limits, ch, uv, g) == DVM_CAL_NEXT_STEP);
            assert(!job.multipoint);
            assert(feed(&job, code) == DVM_CAL_NEXT_STEP);
            assert(feed(&job, code) == DVM_CAL_NEXT_STEP);
            assert(job.step.ground && !memcmp(&job.candidate, &active, sizeof(active)));
            assert(feed(&job, MID + 30) == DVM_CAL_READY_TO_SAVE);
            struct dvm_cal_store expected = active;
            memset(&expected.points[g], 0, sizeof(expected.points[g]));
            expected.zero_code[g] = active.pending_zero_code[g];
            expected.az_code[g] = MID + 30;
            assert(!memcmp(&job.candidate, &expected, sizeof(expected)));
            assert(dvm_cal_external_begin(&job, &active, limits, ch, uv, g) == DVM_CAL_NEXT_STEP);
            assert(feed(&job, code) == DVM_CAL_NEXT_STEP);
            assert(feed(&job, code) == DVM_CAL_NEXT_STEP);
            assert(feed_noise(&job, MID, 134) == DVM_CAL_REJECTED);
            assert(!memcmp(&job.candidate, &active, sizeof(active)));
        }
        assert(dvm_cal_external_begin(&job, &active, limits, ch, 0, UINT8_MAX) == DVM_CAL_NEXT_STEP);
        for (unsigned int phase = 0; phase < 3; phase++) {
            assert(feed(&job, MID + 100) == (phase < 2 ? DVM_CAL_NEXT_STEP : DVM_CAL_READY_TO_SAVE));
            if (phase < 2)
                assert(!memcmp(job.candidate.points, active.points, sizeof(active.points)));
        }
        struct dvm_cal_store expected = active;
        for (uint8_t g = 0; g < 3; g++) {
            expected.pending_zero_code[g] = MID + 100;
            memset(&expected.points[g], 0, sizeof(expected.points[g]));
        }
        assert(!memcmp(&job.candidate, &expected, sizeof(expected)));
    }
}

int main(void)
{
    check_rounds();
    check_rejections();
    check_begin_context();
    check_voltage_and_verify();
    check_quantization();
    check_noise();
    check_accumulation();
    check_invalid_samples();
    check_gain_selection();
    check_multipoint_requirements();
    check_multipoint();
    check_curve_invalidation();
    puts("external_cal: 64/16 samples, gain/multipoint, 1ppm noise, curve isolation passed");
    return 0;
}
