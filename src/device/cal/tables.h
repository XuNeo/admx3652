#pragma once

#include "calibration.h"

/* Active tables, readback and persistence. Only the service touches them. */
int dvm_cal_save_external(struct dvm_calibration* cal, uint8_t channel);
int dvm_cal_snapshot(const struct dvm_calibration* cal,
    uint8_t channel, uint8_t gain, uint8_t* body);
int dvm_cal_point(const struct dvm_calibration* cal,
    uint8_t channel, uint8_t gain, uint8_t slot,
    uint8_t* body);
int dvm_cal_manage(struct dvm_calibration* cal, uint8_t channel,
    uint8_t gain, uint8_t action, uint8_t value);

bool dvm_cal_self_available(struct dvm_calibration* cal, uint8_t channel);
/* Select exact actual rate after normal configuration, never per sample.
 * A load error disables that channel; the other channel remains independent.
 */
int dvm_cal_self_select(struct dvm_calibration* cal, uint32_t actual_mhz);
/* Zero rate reads the active table; explicit reads borrow the idle job scratch
 * without changing the selected rate or either active table.
 */
int dvm_cal_self_snapshot(struct dvm_calibration* cal,
    uint8_t channel, uint32_t rate_mhz,
    uint8_t slot, uint8_t* body);
/* Zero rate clears all tables for this channel, otherwise only the exact rate. */
int dvm_cal_self_clear(struct dvm_calibration* cal, uint8_t channel,
    uint32_t rate_mhz);
void dvm_cal_self_refresh(struct dvm_calibration* cal);
