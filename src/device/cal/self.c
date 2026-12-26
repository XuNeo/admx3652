#include "self.h"

#include <stddef.h>
#include <string.h>

#define SELF_CODE_MAX 0xffffffu
#define SELF_Q_SCALE 256u /* Q24.8 code units per ADC code. */
#define SELF_Q_MAX (SELF_CODE_MAX * SELF_Q_SCALE)
#define SELF_DAC_START 128u
#define SELF_DAC_STEP 12u
#define SELF_FRAME_DIVISOR 1000000u /* mHz * ms per frame. */
#define SELF_FNV_OFFSET_BASIS 2166136261u
#define SELF_FNV_PRIME 16777619u

_Static_assert(sizeof(struct dvm_self_table) == 88, "88-byte self table");

bool dvm_self_table_valid(const struct dvm_self_table* table)
{
    if (table == NULL) {
        return false;
    }

    if (table->rate_mhz == 0) {
        if (table->fingerprint != 0) {
            return false;
        }

        for (unsigned int i = 0; i < DVM_SELF_POINTS; i++) {
            if (table->point[i].high != 0 || table->point[i].low != 0) {
                return false;
            }
        }

        return true;
    }

    if (table->rate_mhz > DVM_SELF_MAX_RATE_MHZ) {
        return false;
    }

    for (unsigned int i = 0; i < DVM_SELF_POINTS; i++) {
        uint32_t high = table->point[i].high;
        uint32_t low = table->point[i].low;
        if (high < SELF_Q_SCALE || high >= SELF_Q_MAX || low < SELF_Q_SCALE || low >= SELF_Q_MAX
            || (i != 0 && (high <= table->point[i - 1].high || low <= table->point[i - 1].low))) {
            return false;
        }
    }

    return true;
}

uint32_t dvm_self_rate(const struct dvm_self_job* job)
{
    if (job == NULL || job->stage > DVM_SELF_LOW_AFTER) {
        return 0;
    }

    return job->stage == DVM_SELF_HIGH ? job->candidate.rate_mhz : DVM_SELF_LOW_ACTUAL_MHZ;
}

uint16_t dvm_self_dac(const struct dvm_self_job* job)
{
    if (job == NULL || job->stage > DVM_SELF_LOW_AFTER || job->point >= DVM_SELF_POINTS) {
        return 0;
    }

    return SELF_DAC_START + SELF_DAC_STEP * job->point;
}

/* Round up to whole conversions at the actual ADC rate. */
static uint32_t self_frames(uint32_t rate_mhz, uint32_t ms)
{
    return ((uint64_t)rate_mhz * ms + SELF_FRAME_DIVISOR - 1) / SELF_FRAME_DIVISOR;
}

static void self_reset_stage(struct dvm_self_job* job)
{
    uint32_t rate = dvm_self_rate(job);
    job->sum = 0;
    job->count = 0;
    job->discard = self_frames(rate, DVM_SELF_DISCARD_MS);
    job->samples = self_frames(rate, DVM_SELF_SAMPLE_MS);
}

static uint32_t self_mean_q8(uint64_t sum, uint32_t count)
{
    return (sum * SELF_Q_SCALE + count / 2) / count;
}

enum dvm_self_progress dvm_self_fail(struct dvm_self_job* job,
    enum dvm_self_reason reason)
{
    if (job != NULL) {
        job->stage = DVM_SELF_BROKEN;
        job->reason = reason == DVM_SELF_REASON_NONE ? DVM_SELF_REASON_DATA : reason;
    }

    return DVM_SELF_FAILED;
}

enum dvm_self_progress dvm_self_begin(struct dvm_self_job* job,
    uint32_t rate_mhz,
    uint32_t fingerprint)
{
    if (job == NULL) {
        return DVM_SELF_FAILED;
    }

    memset(job, 0, sizeof(*job));
    if (rate_mhz == 0 || rate_mhz > DVM_SELF_MAX_RATE_MHZ) {
        return dvm_self_fail(job, DVM_SELF_REASON_RATE);
    }

    job->candidate.rate_mhz = rate_mhz;
    job->candidate.fingerprint = fingerprint;
    job->stage = DVM_SELF_LOW_BEFORE;
    self_reset_stage(job);
    return DVM_SELF_COLLECTING;
}

enum dvm_self_progress dvm_self_consume(struct dvm_self_job* job,
    uint32_t code)
{
    if (job == NULL || job->stage == DVM_SELF_BROKEN) {
        return DVM_SELF_FAILED;
    }

    /* Even discarded and post-READY frames must not conceal saturation. */
    if (code == 0 || code >= SELF_CODE_MAX) {
        return dvm_self_fail(job, DVM_SELF_REASON_SATURATION);
    }

    if (job->stage == DVM_SELF_DONE) {
        return DVM_SELF_READY;
    }

    if (job->stage > DVM_SELF_LOW_AFTER || job->candidate.rate_mhz == 0) {
        return dvm_self_fail(job, DVM_SELF_REASON_DATA);
    }

    if (job->discard != 0) {
        job->discard--;
        return DVM_SELF_COLLECTING;
    }

    job->sum += code;
    if (++job->count < job->samples) {
        return DVM_SELF_COLLECTING;
    }

    if (job->stage == DVM_SELF_LOW_BEFORE) {
        job->low_before_sum = job->sum;
        job->stage = DVM_SELF_HIGH;
    } else if (job->stage == DVM_SELF_HIGH) {
        job->candidate.point[job->point].high = self_mean_q8(job->sum, job->count);
        job->stage = DVM_SELF_LOW_AFTER;
    } else {
        unsigned int point = job->point;

        /* Equal low counts/rates and equal phase discard durations place the
         * high-stage center halfway between low-stage centers. Thus N/rate
         * time weights reduce to 1/2, without a host clock or early rounding.
         * DAC/rate scheduling costs may be unequal: this is an approximation,
         * not dynamic settling/drift validation. Device stages are symmetric.
         * External curve L and inverse L cancel in the same default code
         * domain: low codes are the equivalent raw reference, not uV values.
         */
        uint64_t low_sum = job->low_before_sum + job->sum;
        job->candidate.point[point].low = self_mean_q8(low_sum, 2 * job->count);

        if (point != 0
            && (job->candidate.point[point].high <= job->candidate.point[point - 1].high
                || job->candidate.point[point].low <= job->candidate.point[point - 1].low)) {
            return dvm_self_fail(job, DVM_SELF_REASON_ORDER);
        }

        if (++job->point == DVM_SELF_POINTS) {
            if (!dvm_self_table_valid(&job->candidate)) {
                return dvm_self_fail(job, DVM_SELF_REASON_ORDER);
            }

            job->stage = DVM_SELF_DONE;
            return DVM_SELF_READY;
        }

        job->stage = DVM_SELF_LOW_BEFORE;
    }

    self_reset_stage(job);
    return DVM_SELF_NEXT;
}

static uint32_t self_hash_u32(uint32_t hash, uint32_t value)
{
    for (unsigned int i = 0; i < 4; i++) {
        hash = (hash ^ (uint8_t)value) * SELF_FNV_PRIME;
        value >>= 8;
    }

    return hash;
}

uint32_t dvm_self_fingerprint(const struct dvm_cal_store* store,
    uint8_t channel)
{
    const uint8_t gain = DVM_WIRE_GAIN_X1;
    const uint8_t mask = 1u << gain;
    if (store == NULL || channel >= 2 || !(store->valid_gains & mask)) {
        return 0;
    }

    uint32_t zero = store->zero_code[gain];
    uint32_t reference = store->reference_code[gain];
    uint32_t az = store->az_code[gain];
    uint32_t uv = store->reference_uv[gain];
    if (zero == 0 || reference <= zero || reference >= SELF_CODE_MAX || az == 0
        || az >= SELF_CODE_MAX || !dvm_cal_reference_matches_gain(uv, gain)) {
        return 0;
    }

    uint32_t hash = SELF_FNV_OFFSET_BASIS;
    hash = self_hash_u32(hash, channel);
    hash = self_hash_u32(hash, mask);
    hash = self_hash_u32(hash, zero);
    hash = self_hash_u32(hash, reference);
    hash = self_hash_u32(hash, az);
    hash = self_hash_u32(hash, uv);
    for (unsigned int i = 0; i < DVM_CAL_MAX_POINTS; i++) {
        const struct dvm_cal_point* point = &store->points[i];
        uint32_t point_uv = dvm_get_le32(point->uv);
        if (point_uv != 0 && point->gain == gain) {
            hash = self_hash_u32(hash, dvm_get_le24(point->code));
            hash = self_hash_u32(hash, point_uv);
        }
    }

    return hash;
}

uint32_t dvm_self_apply(const struct dvm_self_table* table,
    uint32_t rate_mhz, uint32_t raw)
{
    if (raw > SELF_CODE_MAX) {
        raw = SELF_CODE_MAX;
    }

    if (table == NULL || table->rate_mhz == 0 || table->rate_mhz != rate_mhz) {
        return raw;
    }

    uint32_t x = raw * SELF_Q_SCALE;
    unsigned int i = 0;
    while (i + 2 < DVM_SELF_POINTS && x > table->point[i + 1].high) {
        i++;
    }

    uint32_t high = table->point[i].high;
    uint32_t low = table->point[i].low;
    uint32_t next_high = table->point[i + 1].high;
    uint32_t next_low = table->point[i + 1].low;
    if (high >= next_high || low >= next_low || next_low >= SELF_Q_MAX) {
        return raw;
    }

    uint64_t span = next_high - high;
    uint64_t rise = next_low - low;
    uint64_t base = (uint64_t)low * span;
    uint64_t distance = x >= high ? x - high : high - x;
    uint64_t change = distance * rise;
    uint64_t numerator;
    if (x < high) {
        if (change >= base) {
            return 0;
        }

        numerator = base - change;
    } else {
        /* Bound before addition: even steep extrapolation cannot overflow. */
        if (change >= (uint64_t)(SELF_Q_MAX - low) * span) {
            return SELF_CODE_MAX;
        }

        numerator = base + change;
    }

    uint64_t denominator = span * SELF_Q_SCALE;
    /* Divide before rounding so numerator + denominator/2 cannot overflow. */
    uint32_t corrected = numerator / denominator;
    if (numerator % denominator >= denominator / 2u) {
        corrected++;
    }

    return corrected;
}
