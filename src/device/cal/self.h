#pragma once

#include "store.h"

#define DVM_SELF_POINTS 10u
#define DVM_SELF_LOW_RATE_MHZ 50000u
#define DVM_SELF_LOW_ACTUAL_MHZ 49960u
#define DVM_SELF_MAX_RATE_MHZ 12500000u
#define DVM_SELF_DISCARD_MS 100u /* Short experiment, not a stability guarantee. */
#define DVM_SELF_SAMPLE_MS 200u

/* Native record: 88 bytes, Q24.8 means in the default ADC code domain.
 * rate_mhz == 0 is inactive. Frontend gain is always x1 (gain index 0).
 */
struct dvm_self_table {
    uint32_t rate_mhz;
    uint32_t fingerprint;
    struct
    {
        uint32_t high;
        uint32_t low;
    } point[DVM_SELF_POINTS];
};

enum dvm_self_stage {
    DVM_SELF_LOW_BEFORE = 0,
    DVM_SELF_HIGH = 1,
    DVM_SELF_LOW_AFTER = 2,
    DVM_SELF_IDLE,
    DVM_SELF_DONE,
    DVM_SELF_BROKEN,
};

enum dvm_self_progress {
    DVM_SELF_FAILED = -1,
    DVM_SELF_COLLECTING = 0,
    DVM_SELF_NEXT,
    DVM_SELF_READY,
};

enum dvm_self_reason {
    DVM_SELF_REASON_NONE = 0,
    DVM_SELF_REASON_RATE,
    DVM_SELF_REASON_SATURATION,
    DVM_SELF_REASON_ORDER,
    DVM_SELF_REASON_DATA,
};

struct dvm_self_job {
    struct dvm_self_table candidate;
    uint64_t sum;
    uint64_t low_before_sum;
    uint32_t samples; /* Target for the current stage, excluding discarded frames. */
    uint32_t discard;
    uint32_t count;
    uint8_t point;
    enum dvm_self_stage stage;
    enum dvm_self_reason reason;
};

/* Caller owns ADC/DAC and phase boundaries; no reads, locks or clocks here.
 * Set the returned rate and DAC at begin and each NEXT. Feed only this
 * stage's frames, with default ADC coefficients, x1 and the same channel.
 * Reject gaps/foreign frames with fail(); never publish before READY.
 */
enum dvm_self_progress dvm_self_begin(struct dvm_self_job* job,
    uint32_t rate_mhz,
    uint32_t fingerprint);
enum dvm_self_progress dvm_self_consume(struct dvm_self_job* job,
    uint32_t code);
enum dvm_self_progress dvm_self_fail(struct dvm_self_job* job,
    enum dvm_self_reason reason);
uint32_t dvm_self_rate(const struct dvm_self_job* job);
uint16_t dvm_self_dac(const struct dvm_self_job* job);

/* Zero-rate tables are canonical all-zero records. Active tables require
 * strictly increasing high AND low means and non-saturated 24-bit values.
 */
bool dvm_self_table_valid(const struct dvm_self_table* table);
uint32_t dvm_self_fingerprint(const struct dvm_cal_store* store,
    uint8_t channel);

/* Caller validates the whole table once on load/save/READY, not per sample.
 * Rate mismatch/inactive table passes raw through (clamped to 24 bits).
 * Endpoint segments extrapolate and saturate; outside is NOT calibrated.
 * Apply once per sample, before the external x1 calibration conversion.
 * Caller also checks fingerprint against its current external x1 base.
 */
uint32_t dvm_self_apply(const struct dvm_self_table* table,
    uint32_t rate_mhz, uint32_t raw);
