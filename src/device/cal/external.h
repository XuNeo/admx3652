#pragma once

#include "store.h"

struct dvm_cal_report {
    int32_t raw_code[2]; /* Unsigned ADC code in a signed slot; INT32_MIN if absent. */
    enum dvm_cal_reason reason;
    uint8_t context; /* Failed channel mask in bits 1:0, gain in bits 3:2. */
};

struct dvm_cal_limits {
    /* Theoretical input voltage at one-sided full scale with default ADC
     * coefficients, and allowable uncalibrated zero error in raw codes.
     */
    uint32_t full_uv_min;
    uint32_t full_uv_max;
    uint32_t zero_max_codes;
};

struct dvm_cal_step {
    uint8_t gain; /* UINT8_MAX when no step is available. */
    bool ground; /* Select internal REF_GND rather than the external input. */
};

enum dvm_cal_phase {
    DVM_CAL_PHASE_IDLE = 0,
    DVM_CAL_PHASE_ZERO,
    DVM_CAL_PHASE_REFERENCE,
    DVM_CAL_PHASE_VERIFY,
    DVM_CAL_PHASE_BASELINE,
    DVM_CAL_PHASE_READY,
    DVM_CAL_PHASE_FAILED,
};

enum dvm_cal_progress {
    DVM_CAL_REJECTED = -1,
    DVM_CAL_COLLECTING,
    DVM_CAL_NEXT_STEP,
    DVM_CAL_READY_TO_SAVE,
};

struct dvm_cal_stats {
    uint64_t sum;
    uint64_t sum_squares;
    uint32_t low;
    uint32_t high;
    uint8_t count;
};

struct dvm_cal_job {
    struct dvm_cal_report report;
    struct dvm_cal_store candidate;
    struct dvm_cal_step step;
    const struct dvm_cal_limits* limits;
    struct dvm_cal_stats stats;
    uint8_t channel;
    uint8_t resolved_gain;
    bool multipoint;
    uint32_t reference_uv;
    uint32_t reference_code;
    enum dvm_cal_phase phase;
};

bool dvm_external_cal_valid(uint32_t uv);
void dvm_cal_report_init(struct dvm_cal_report* report);

/* The caller owns the ADC, rejects data gaps, discards old-phase samples
 * at the step boundary and only saves on DVM_CAL_READY_TO_SAVE.
 */
/* UINT8_MAX first retains nominal-point selection; non-nominal uv uses
 * the most sensitive gain that contains it. Explicit gains are 0..2.
 * Non-nominal points require an active base pair and stop after VERIFY.
 */
enum dvm_cal_progress dvm_cal_external_begin(struct dvm_cal_job* job,
    const struct dvm_cal_store* active,
    const struct dvm_cal_limits limits[3],
    uint8_t channel, uint32_t uv,
    uint8_t gain);
enum dvm_cal_progress dvm_cal_external_consume(struct dvm_cal_job* job, uint8_t channel,
    uint32_t raw_code);

/* Accepts a started or zero-initialized job, or NULL if no job exists. */
void dvm_cal_external_fail(struct dvm_cal_job* job, enum dvm_cal_reason reason);
