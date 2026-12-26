#include "external.h"

#include <string.h>

#define ADC_MID 0x800000u
#define ADC_MAX 0xffffffu
#define CAL_SAMPLES 64u
/* After switching from x10 to x0.1 the first reference window can
 * still drift past the 5 ppm check. Allow 320 ms at 50 SPS to settle.
 */
#define CAL_SETTLING 16u
#define CAL_TOTAL (CAL_SETTLING + CAL_SAMPLES)
#define MAX_NOISE_CODES (ADC_MID / 20000) /* 50 ppm of one-sided ADC span. */
#define MIN_REFERENCE_CODES (ADC_MID / 10000) /* Reject a degenerate slope. */
#define VERIFY_PPM 5u /* Relative error of the converted reference. */
#define PPM_SCALE 1000000u
#define MEAN_NOISE_LIMIT                                                         \
    ((uint64_t)ADC_MID * ADC_MID * CAL_SAMPLES * CAL_SAMPLES * (CAL_SAMPLES - 1) \
        / ((uint64_t)PPM_SCALE * PPM_SCALE))

_Static_assert(CAL_TOTAL <= UINT8_MAX, "calibration count must fit uint8_t");

void dvm_cal_report_init(struct dvm_cal_report* report)
{
    *report = (struct dvm_cal_report) { .raw_code = { INT32_MIN, INT32_MIN } };
}

static uint8_t automatic_gain(uint32_t uv)
{
    for (uint8_t gain = 0; gain < 3; gain++) {
        if (dvm_cal_reference_matches_gain(uv, gain))
            return gain;
    }

    if (uv <= dvm_cal_nominal_uv(DVM_WIRE_GAIN_X10))
        return DVM_WIRE_GAIN_X10;
    if (uv <= dvm_cal_nominal_uv(DVM_WIRE_GAIN_X1))
        return DVM_WIRE_GAIN_X1;
    return DVM_WIRE_GAIN_X0P1;
}

bool dvm_external_cal_valid(uint32_t uv)
{
    return uv <= DVM_CAL_MAX_UV;
}

static void clear_step(struct dvm_cal_job* job)
{
    job->step = (struct dvm_cal_step) { .gain = UINT8_MAX };
}

void dvm_cal_external_fail(struct dvm_cal_job* job, enum dvm_cal_reason reason)
{
    if (!job || job->phase == DVM_CAL_PHASE_FAILED)
        return;

    if (job->phase == DVM_CAL_PHASE_IDLE)
        dvm_cal_report_init(&job->report);

    job->report.reason = reason;
    job->phase = DVM_CAL_PHASE_FAILED;
    clear_step(job);
}

static enum dvm_cal_progress reject(struct dvm_cal_job* job,
    enum dvm_cal_reason reason, unsigned int channels)
{
    uint8_t gain = job->step.gain;
    if (job->phase == DVM_CAL_PHASE_READY)
        gain = job->reference_uv == 0 ? DVM_WIRE_GAIN_X10 : job->resolved_gain;

    /* Failure initializes an idle report and clears the step. Assign the
     * context afterwards using the saved gain, never the no-step sentinel.
     */
    dvm_cal_external_fail(job, reason);
    if (channels != 0 && gain < 3)
        job->report.context = (uint8_t)(channels | ((unsigned int)gain << 2));
    return DVM_CAL_REJECTED;
}

static enum dvm_cal_progress next_step(struct dvm_cal_job* job,
    enum dvm_cal_phase phase, uint8_t gain)
{
    job->phase = phase;
    job->step = (struct dvm_cal_step) { .gain = gain,
        .ground = phase == DVM_CAL_PHASE_BASELINE };
    memset(&job->stats, 0, sizeof(job->stats));
    job->stats.low = ADC_MAX;

    dvm_cal_report_init(&job->report);
    return DVM_CAL_NEXT_STEP;
}

enum dvm_cal_progress dvm_cal_external_begin(struct dvm_cal_job* job,
    const struct dvm_cal_store* active,
    const struct dvm_cal_limits limits[3],
    uint8_t channel, uint32_t uv,
    uint8_t gain)
{
    if (gain == UINT8_MAX)
        gain = automatic_gain(uv);

    memset(job, 0, sizeof(*job));
    clear_step(job);
    if (channel >= 2 || gain >= 3 || !dvm_external_cal_valid(uv))
        return reject(job, DVM_CAL_INVALID_REFERENCE, 0);
    job->channel = channel;
    job->resolved_gain = gain;
    job->multipoint = uv != 0 && !dvm_cal_reference_matches_gain(uv, gain);

    if (!active)
        return reject(job, DVM_CAL_STORAGE_ERROR, 0);

    if (uv != 0) {
        unsigned int mask = 1u << channel;
        bool zero_ready = active->zero_ready;
        job->step.gain = gain;
        if (job->multipoint) {
            if (!(active->valid_gains & (1u << gain))) {
                enum dvm_cal_reason reason = zero_ready ? DVM_CAL_INVALID_COEFFICIENT
                                                        : DVM_CAL_ZERO_REQUIRED;
                return reject(job, reason, mask);
            }
            uint32_t zero = active->zero_code[gain];
            uint32_t ref = active->reference_code[gain];
            if (zero == 0 || ref >= ADC_MAX || ref <= zero || ref - zero <= MIN_REFERENCE_CODES
                || !dvm_cal_reference_matches_gain(active->reference_uv[gain], gain))
                return reject(job, DVM_CAL_INVALID_COEFFICIENT, mask);
        } else if (!zero_ready) {
            return reject(job, DVM_CAL_ZERO_REQUIRED, mask);
        }
    }

    memcpy(&job->candidate, active, sizeof(job->candidate));
    job->limits = limits;
    job->reference_uv = uv;

    /* Start with the least sensitive range for an external short. */
    if (uv == 0)
        return next_step(job, DVM_CAL_PHASE_ZERO, DVM_WIRE_GAIN_X0P1);
    return next_step(job, DVM_CAL_PHASE_REFERENCE, gain);
}

/* Bound the default-coefficient reading without assigning it a nominal
 * volts-per-code. A possible code lies between ref * ADC_MID / full_uv_max
 * and ref * ADC_MID / full_uv_min, plus the allowed zero error either way.
 * Cross-multiply to keep both comparisons exact and integral.
 */
static bool input_matches(const struct dvm_cal_job* job, uint32_t code)
{
    const struct dvm_cal_limits* limits = &job->limits[job->step.gain];
    int64_t centered = (int64_t)code - ADC_MID;
    int64_t expected = job->step.ground ? 0 : (int64_t)job->reference_uv * ADC_MID;

    return (centered + limits->zero_max_codes) * limits->full_uv_max >= expected
        && (centered - limits->zero_max_codes) * limits->full_uv_min <= expected;
}

static enum dvm_cal_progress finish(struct dvm_cal_job* job)
{
    job->phase = DVM_CAL_PHASE_READY;
    clear_step(job);
    return DVM_CAL_READY_TO_SAVE;
}

static uint32_t average(const struct dvm_cal_stats* stats)
{
    return (stats->sum + CAL_SAMPLES / 2) / CAL_SAMPLES;
}

static uint32_t reference_zero(const struct dvm_cal_job* job, uint8_t gain)
{
    return job->multipoint ? job->candidate.zero_code[gain]
                           : job->candidate.pending_zero_code[gain];
}

static bool reference_matches(const struct dvm_cal_job* job, uint32_t code)
{
    uint32_t ref = job->reference_code;
    uint32_t span = ref - reference_zero(job, job->step.gain);
    uint32_t diff = code > ref ? code - ref : ref - code;

    /* Candidate conversion is U = ref * (code - zero) / span. Compare
     * abs(U - ref) / ref <= 5 ppm without rounding U to whole microvolts.
     * The nonzero ref cancels; allow one ADC code for mean quantization.
     */
    return (uint64_t)diff * PPM_SCALE <= (uint64_t)span * VERIFY_PPM + PPM_SCALE;
}

/* Unbiased variance of the mean is (N * sum(x*x) - sum(x)^2) /
 * (N*N*(N-1)). Raw 24-bit codes and N=64 keep all products in uint64_t,
 * including MID*MID*N*N*(N-1). The latter bound is just below UINT64_MAX.
 */
static uint64_t mean_variance_numerator(const struct dvm_cal_stats* stats)
{
    return CAL_SAMPLES * stats->sum_squares - stats->sum * stats->sum;
}

static enum dvm_cal_progress finish_step(struct dvm_cal_job* job)
{
    uint8_t gain = job->step.gain;
    uint8_t ch = job->channel;
    unsigned int mask = 1u << ch;
    const struct dvm_cal_stats* stats = &job->stats;
    uint32_t mean = average(stats);

    job->report.raw_code[ch] = (int32_t)mean;
    if (stats->high - stats->low > MAX_NOISE_CODES)
        return reject(job, DVM_CAL_UNSTABLE, mask);
    if (mean_variance_numerator(stats) > MEAN_NOISE_LIMIT)
        return reject(job, DVM_CAL_UNSTABLE, mask);
    if (!input_matches(job, mean))
        return reject(job, DVM_CAL_INPUT_MISMATCH, mask);

    switch (job->phase) {
    case DVM_CAL_PHASE_ZERO:
        job->candidate.pending_zero_code[gain] = mean;
        if (gain == DVM_WIRE_GAIN_X0P1)
            return next_step(job, DVM_CAL_PHASE_ZERO, DVM_WIRE_GAIN_X1);
        if (gain == DVM_WIRE_GAIN_X1)
            return next_step(job, DVM_CAL_PHASE_ZERO, DVM_WIRE_GAIN_X10);
        job->candidate.zero_ready = true;
        dvm_cal_store_clear(&job->candidate, UINT8_MAX, true);
        return finish(job);

    case DVM_CAL_PHASE_REFERENCE: {
        int32_t span = (int32_t)mean - (int32_t)reference_zero(job, gain);
        if (span <= (int32_t)(job->multipoint ? 0 : MIN_REFERENCE_CODES))
            return reject(job, DVM_CAL_INVALID_COEFFICIENT, mask);
        job->reference_code = mean;
        return next_step(job, DVM_CAL_PHASE_VERIFY, gain);
    }

    case DVM_CAL_PHASE_VERIFY: {
        if (!reference_matches(job, mean))
            return reject(job, DVM_CAL_INVALID_COEFFICIENT, mask);
        if (job->multipoint) {
            int ret = dvm_cal_store_point(&job->candidate, gain, job->reference_code,
                job->reference_uv);
            if (ret < 0)
                return reject(job, DVM_CAL_INVALID_COEFFICIENT, mask);
            job->report.raw_code[ch] = (int32_t)job->reference_code;
            return finish(job);
        }
        return next_step(job, DVM_CAL_PHASE_BASELINE, gain);
    }

    case DVM_CAL_PHASE_BASELINE:
        dvm_cal_store_clear(&job->candidate, gain, true);
        job->candidate.zero_code[gain] = job->candidate.pending_zero_code[gain];
        job->candidate.reference_code[gain] = job->reference_code;
        job->candidate.az_code[gain] = mean;
        job->report.raw_code[ch] = (int32_t)job->reference_code;
        job->candidate.reference_uv[gain] = job->reference_uv;
        job->candidate.valid_gains |= (uint8_t)(1u << gain);
        return finish(job);

    default:
        return reject(job, DVM_CAL_ADC_ERROR, mask);
    }
}

enum dvm_cal_progress dvm_cal_external_consume(struct dvm_cal_job* job, uint8_t channel,
    uint32_t raw_code)
{
    if (job->phase == DVM_CAL_PHASE_FAILED)
        return DVM_CAL_REJECTED;
    if (job->phase == DVM_CAL_PHASE_IDLE)
        return reject(job, DVM_CAL_ADC_ERROR, 0);

    if (channel != job->channel)
        return reject(job, DVM_CAL_ADC_ERROR, 1u << job->channel);

    if (raw_code == 0 || raw_code >= ADC_MAX) {
        if (raw_code <= ADC_MAX)
            job->report.raw_code[channel] = (int32_t)raw_code;
        return reject(job, DVM_CAL_ADC_ERROR, 1u << channel);
    }

    if (job->phase == DVM_CAL_PHASE_READY)
        return DVM_CAL_READY_TO_SAVE;

    struct dvm_cal_stats* stats = &job->stats;
    if (stats->count >= CAL_TOTAL || stats->count++ < CAL_SETTLING)
        return DVM_CAL_COLLECTING;

    stats->sum += raw_code;
    stats->sum_squares += (uint64_t)raw_code * raw_code;
    if (raw_code < stats->low)
        stats->low = raw_code;
    if (raw_code > stats->high)
        stats->high = raw_code;

    if (stats->count == CAL_TOTAL)
        return finish_step(job);

    return DVM_CAL_COLLECTING;
}
