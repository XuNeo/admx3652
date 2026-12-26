#pragma once

#include "calibration.h"

static inline bool dvm_cal_handler_active(const struct dvm_calibration* cal)
{
    return cal->running;
}

/* Start/advance/abort: 0 while in progress, 1 when the report can be sent,
 * or negative errno if the ADC could not be stopped or restored safely.
 */
int dvm_cal_handler_start(struct dvm_calibration* cal,
    struct dvm_acquisition* acquisition, struct dvm_config* normal);
int dvm_cal_handler_advance(struct dvm_calibration* cal,
    struct dvm_acquisition* acquisition, struct dvm_config* normal);
int dvm_cal_handler_abort(struct dvm_calibration* cal,
    struct dvm_acquisition* acquisition, struct dvm_config* normal);
