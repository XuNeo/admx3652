#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include "external.h"
#include "self.h"

struct dvm_acquisition;
struct dvm_acquisition_span;
struct dvm_config;
struct dvm_voltage_segment;

/* UART and NSH submit the same decoded command. op == 0 means idle. */
struct dvm_cal_request {
    union {
        uint32_t reference_uv;
        uint32_t rate_mhz;
    };
    uint8_t op;
    uint8_t channel;
    uint8_t gain;
    uint8_t action;
    uint8_t value;
};

/* Caller-owned, zero-initialized before first use. Fields are module-private. */
struct dvm_calibration {
    struct dvm_cal_store active[2];
    struct dvm_self_table self[2];
    uint32_t selected_rate;
    bool storage_ready[2];
    bool self_storage_ready[2];
    bool self_valid[2];

    /* Only the reserved operation can own the job and its report. */
    union {
        struct dvm_cal_job job;
        struct {
            struct dvm_self_job self_job;
            struct dvm_cal_report self_report;
        };
    };
    struct dvm_cal_request request;
    clock_t started;
    int result;
    enum dvm_cal_progress progress;
    uint16_t stream_sequence;
    bool local;
    bool running;
};

/* Load external coefficients; select self calibration after configuring the ADC. */
int dvm_cal_load(struct dvm_calibration* cal);

/* Consume borrows a span, validates CAL records and may stop acquisition. */
int dvm_cal_consume(struct dvm_calibration* cal, struct dvm_acquisition* acquisition,
    const struct dvm_acquisition_span* span);

/* Cap a poll timeout by the running capture deadline; negative means no cap. */
int dvm_cal_timeout(const struct dvm_calibration* cal, int max_ms);

/* body is a payload-only buffer (at least DVM_CAL_SNAPSHOT_SIZE bytes).
 * Submit returns 0 for a query, 1 for a reserved mutation, or -errno.
 * Take local replies to queries immediately and returns 1 only for a mutation.
 * The caller owns command arbitration and UART retry/replay.
 */
int dvm_cal_submit(struct dvm_calibration* cal, uint8_t op,
    const uint8_t* args, uint8_t len, uint8_t* body, uint8_t* size);
int dvm_cal_take_local(struct dvm_calibration* cal);
void dvm_cal_local_online(bool online);

/* Step only after stopping and draining normal acquisition. Step and abort
 * return 0 to wait, 1 to finish, or a negative fatal error. On 1 call finish
 * once, before another command. Finish releases the reservation and returns
 * DVM_RESULT_*; it only writes a payload for report-bearing UART mutations.
 */
int dvm_cal_step(struct dvm_calibration* cal,
    struct dvm_acquisition* acquisition, struct dvm_config* config);
int dvm_cal_finish(struct dvm_calibration* cal, uint8_t* body, uint8_t* size,
    bool* local, bool* replay);
int dvm_cal_abort(struct dvm_calibration* cal,
    struct dvm_acquisition* acquisition, struct dvm_config* config, int error);
void dvm_cal_select(struct dvm_calibration* cal, uint32_t actual_mhz);

/* Voltage-mode helpers, in acquisition order: rate correction, AZ baseline,
 * then voltage conversion. RAW delivery bypasses these helpers entirely.
 */
uint32_t dvm_cal_correct(const struct dvm_calibration* cal, const struct dvm_config* config,
    uint8_t logical_channel, uint32_t code);
uint32_t dvm_cal_baseline(const struct dvm_calibration* cal, const struct dvm_config* config,
    uint8_t input);
int32_t dvm_cal_voltage(const struct dvm_calibration* cal, uint8_t ch,
    uint8_t gain, uint32_t code, struct dvm_voltage_segment* segment);
