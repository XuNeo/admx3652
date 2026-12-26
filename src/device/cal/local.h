#pragma once

#include "calibration.h"

/* UART and local commands share one slot. Only the service runs the job. */
bool dvm_cal_reserve_uart(void);
void dvm_cal_complete(const struct dvm_cal_report* report);
void dvm_cal_local_online(bool online);

/* Optional output: a dvm_cal_report for calibration, DVM_CAL_SNAPSHOT_SIZE
 * bytes for metadata, or DVM_CAL_POINT_SIZE bytes for a point query.
 * Management operations have no output. Errors leave the output untouched.
 */
int dvm_cal_local_command(const struct dvm_cal_request* request,
    void* body);
bool dvm_cal_local_request(struct dvm_cal_request* request);
void dvm_cal_local_reply(int result, const void* body, uint8_t size);
