#pragma once

#include <stdbool.h>
#include <stdint.h>

struct dvm_config;
struct dvm_calibration;
struct dvm_acquisition_span;

struct dvm_measurement {
    int32_t zero[2];
    uint8_t next_gain[2]; /* Candidate requested by AGC; config owns the active gain. */
};

void dvm_measurement_reset(struct dvm_measurement* m, const struct dvm_config* cfg);
/* Reset only the AZ history at an acquisition/configuration boundary. */
void dvm_measurement_clear_zero(struct dvm_measurement* m);
void dvm_measurement_configured(struct dvm_measurement* m, const struct dvm_config* cfg);

/* Consume a span classified by dvm_acquisition. auto_range permits AGC during
 * normal acquisition only; the channel and AGC flags still apply. A paused
 * span (output == false) updates AGC/AZ without rewriting the records.
 * True means the borrowed records now contain the DATA payload. The caller
 * owns discontinuity reporting; gap/invalid metadata stays unchanged.
 */
bool dvm_measurement_consume(struct dvm_measurement* m, const struct dvm_config* cfg,
    const struct dvm_calibration* cal, struct dvm_acquisition_span* span,
    bool output, bool auto_range);
