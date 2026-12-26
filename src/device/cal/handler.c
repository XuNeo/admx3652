#include "handler.h"

#include "acquisition.h"
#include "config.h"
#include "log.h"
#include "self_store.h"
#include "tables.h"

#include <errno.h>
#include <inttypes.h>

#include <nuttx/clock.h>

#define CAL_RATE_MHZ 50000u
#define CAL_TIMEOUT_MS 3000

/* Coarse input acceptance bounds with default ADC coefficients, not an
 * accuracy specification. Cover the board reference and front-end scale;
 * zero may deviate by 0.1% of the one-sided ADC span. Gain order is x1,
 * x0.1, x10. Keep these fixed: no optional board macro gates calibration.
 */
static const struct dvm_cal_limits g_cal_limits[3] = {
    { 2100000, 2600000, 0x800000 / 1000 },
    { 21000000, 26000000, 0x800000 / 1000 },
    { 210000, 260000, 0x800000 / 1000 },
};

static int start_capture(struct dvm_calibration* cal,
    struct dvm_acquisition* acquisition, uint8_t mask)
{
    int ret = dvm_acquisition_start(acquisition, mask, NULL);
    if (ret < 0)
        return ret;
    cal->started = clock_systime_ticks();
    cal->progress = DVM_CAL_COLLECTING;
    return 0;
}

static int external_step(struct dvm_calibration* cal,
    struct dvm_acquisition* acquisition, uint8_t dac)
{
    const struct dvm_cal_step* step = &cal->job.step;
    struct dvm_config cfg = {
        .request_mhz = CAL_RATE_MHZ,
        .channels = 1u << (cal->request.channel + (step->ground ? DVM_GND0 : DVM_CH0)),
        .gain = { step->gain, step->gain },
        .dac = dac,
    };
    int ret = dvm_acquisition_configure(acquisition, &cfg, NULL);
    if (ret < 0)
        return ret;
#ifdef CONFIG_DAQ1000_DVM_LOG_INFO
    if (cal->local) {
        static const char* const phase[] = {
            [DVM_CAL_PHASE_ZERO] = "zero",
            [DVM_CAL_PHASE_REFERENCE] = "reference",
            [DVM_CAL_PHASE_VERIFY] = "verify",
            [DVM_CAL_PHASE_BASELINE] = "baseline",
        };
        static const char* const gain[] = { "x1", "x0.1", "x10" };
        dvminfo("cal", "CH%u ext %s %s\n", cal->request.channel,
            gain[step->gain], phase[cal->job.phase]);
    }
#endif
    return start_capture(cal, acquisition, dvm_scan_mask(&cfg));
}

static void finish_capture(struct dvm_calibration* cal,
    struct dvm_acquisition* acquisition, const struct dvm_config* normal)
{
    dvm_acquisition_reset(acquisition, dvm_scan_mask(normal));
    acquisition->sequence = cal->stream_sequence;
    cal->running = false;
}

static int external_finish(struct dvm_calibration* cal,
    struct dvm_acquisition* acquisition, struct dvm_config* normal)
{
    bool save = cal->progress == DVM_CAL_READY_TO_SAVE && cal->job.report.reason == DVM_CAL_OK;
    int ret = dvm_acquisition_configure(acquisition, normal, NULL);
    if (ret < 0)
        return ret;

    if (save) {
        uint8_t channel = cal->request.channel;
        if (cal->local)
            dvminfo("cal", "CH%u ext: saving\n", channel);
        ret = dvm_cal_save_external(cal, channel);
        if (ret < 0) {
            dvmerror("cal", "calibration save failed: %d\n", ret);
            dvm_cal_external_fail(&cal->job, DVM_CAL_STORAGE_ERROR);
        }
    }

    finish_capture(cal, acquisition, normal);
    return 1;
}

static int begin_external(struct dvm_calibration* cal)
{
    const struct dvm_cal_request* req = &cal->request;
    uint8_t channel = req->channel;
    if (!cal->storage_ready[channel]) {
        dvm_cal_report_init(&cal->job.report);
        cal->job.report.reason = DVM_CAL_STORAGE_ERROR;
        return 1;
    }
    cal->progress = dvm_cal_external_begin(&cal->job, &cal->active[channel], g_cal_limits,
        channel, req->reference_uv, req->gain);
    return cal->progress == DVM_CAL_REJECTED ? 1 : 0;
}

static int stop_step(struct dvm_calibration* cal, struct dvm_acquisition* acquisition,
    enum dvm_cal_progress progress)
{
    int ret = dvm_acquisition_stop(acquisition);
    if (ret < 0)
        return ret;
    /* Read out the tail, including any reported overrun, before proceeding. */
    cal->progress = progress;
    return 0;
}

static void fail_capture(struct dvm_calibration* cal, enum dvm_self_reason reason)
{
    if (cal->request.op == DVM_CMD_SELF_CAL)
        dvm_self_fail(&cal->self_job, reason);
    else
        dvm_cal_external_fail(&cal->job, DVM_CAL_ADC_ERROR);
}

static enum dvm_cal_progress consume_sample(struct dvm_calibration* cal, uint32_t code)
{
    if (cal->request.op != DVM_CMD_SELF_CAL)
        return dvm_cal_external_consume(&cal->job, cal->request.channel, code);

    switch (dvm_self_consume(&cal->self_job, code)) {
    case DVM_SELF_COLLECTING:
        return DVM_CAL_COLLECTING;
    case DVM_SELF_NEXT:
        return DVM_CAL_NEXT_STEP;
    case DVM_SELF_READY:
        return DVM_CAL_READY_TO_SAVE;
    default:
        return DVM_CAL_REJECTED;
    }
}

/* The capture has stopped, but its tail still belongs to this step. */
static bool draining_capture(const struct dvm_calibration* cal)
{
    return cal->running && cal->progress != DVM_CAL_COLLECTING;
}

int dvm_cal_consume(struct dvm_calibration* cal, struct dvm_acquisition* acquisition,
    const struct dvm_acquisition_span* span)
{
    bool draining = draining_capture(cal);
    if (span->gap || span->invalid) {
        fail_capture(cal, DVM_SELF_REASON_DATA);
        int ret = draining ? 0 : stop_step(cal, acquisition, DVM_CAL_REJECTED);
        dvmwarn("cal", "CH%u %s: ADC gap or invalid sample\n", cal->request.channel,
            cal->request.op == DVM_CMD_SELF_CAL ? "self" : "ext");
        return ret;
    }
    for (uint8_t i = 0; i < span->count; i++) {
        const struct adc_msg_s* sample = &span->records[i];
        bool foreign = sample->am_channel != 0;
        uint32_t code = sample->am_data; /* Negative signed values also exceed full scale. */
        if (foreign || code == 0 || code >= 0xffffff) {
            fail_capture(cal, foreign ? DVM_SELF_REASON_DATA : DVM_SELF_REASON_SATURATION);
            return draining ? 0 : stop_step(cal, acquisition, DVM_CAL_REJECTED);
        }
        /* Old-phase records still need validation, even after the ADC stops. */
        if (draining)
            continue;
        enum dvm_cal_progress progress = consume_sample(cal, code);
        if (progress != DVM_CAL_COLLECTING) {
            int ret = stop_step(cal, acquisition, progress);
            if (ret < 0)
                return ret;
            draining = true;
        }
    }
    return 0;
}

static int self_step(struct dvm_calibration* cal,
    struct dvm_acquisition* acquisition)
{
    struct dvm_config cfg = {
        .request_mhz = cal->self_job.stage == DVM_SELF_HIGH ? cal->request.rate_mhz : DVM_SELF_LOW_RATE_MHZ,
        .channels = 1u << (DVM_DAC0 + cal->request.channel),
        .gain = { DVM_WIRE_GAIN_X1, DVM_WIRE_GAIN_X1 },
        .dac = dvm_self_dac(&cal->self_job),
    };
    int ret = dvm_acquisition_configure(acquisition, &cfg, NULL);
    if (ret < 0)
        return ret;
    if (cfg.rate_mhz != dvm_self_rate(&cal->self_job))
        return -EINVAL;
#ifdef CONFIG_DAQ1000_DVM_LOG_INFO
    if (cal->local) {
        static const char* const phase[] = {
            [DVM_SELF_LOW_BEFORE] = "low-before",
            [DVM_SELF_HIGH] = "high",
            [DVM_SELF_LOW_AFTER] = "low-after",
        };
        dvminfo("cal", "CH%u self %u/%u DAC %u %s @ %" PRIu32 " mHz\n",
            cal->request.channel, cal->self_job.point + 1u, DVM_SELF_POINTS, cfg.dac,
            phase[cal->self_job.stage], cfg.rate_mhz);
    }
#endif
    return start_capture(cal, acquisition, dvm_scan_mask(&cfg));
}

static int self_finish(struct dvm_calibration* cal,
    struct dvm_acquisition* acquisition, struct dvm_config* normal)
{
    bool save = cal->progress == DVM_CAL_READY_TO_SAVE
        && cal->self_job.reason == DVM_SELF_REASON_NONE;
    cal->self_report.reason = save ? DVM_CAL_OK : DVM_CAL_ADC_ERROR;
    if (save) {
        if (cal->local)
            dvminfo("cal", "CH%u self: saving @ %" PRIu32 " mHz\n", cal->request.channel,
                cal->self_job.candidate.rate_mhz);
        int ret = dvm_self_store_save(&cal->self_job.candidate, cal->request.channel);
        if (ret < 0) {
            dvmerror("cal", "self: save failed: %d\n", ret);
            cal->self_report.reason = DVM_CAL_STORAGE_ERROR;
        }
    } else if (cal->self_job.reason == DVM_SELF_REASON_ORDER) {
        dvmwarn("cal", "self: ADC curve is not monotonic\n");
    } else if (cal->self_job.reason == DVM_SELF_REASON_SATURATION) {
        dvmwarn("cal", "self: ADC code saturated\n");
    }
    int ret = dvm_acquisition_configure(acquisition, normal, NULL);
    if (ret < 0)
        return ret;
    /* The completed candidate remains available for the report. Restore only
     * the normal actual-rate tables, not the rate just calibrated.
     */
    ret = dvm_cal_self_select(cal, normal->rate_mhz);
    if (ret < 0)
        dvmwarn("cal", "self: active tables unavailable: %d\n", ret);
    finish_capture(cal, acquisition, normal);
    return 1;
}

static int begin_self(struct dvm_calibration* cal,
    struct dvm_acquisition* acquisition, struct dvm_config* normal)
{
    const struct dvm_cal_request* req = &cal->request;
    uint8_t channel = req->channel;
    dvm_cal_report_init(&cal->self_report);
    cal->self_report.context = 1u << channel;
    if (!cal->storage_ready[channel] || !dvm_cal_self_available(cal, channel)) {
        cal->self_report.reason = DVM_CAL_STORAGE_ERROR;
        return 1;
    }
    if (!(cal->active[channel].valid_gains & 1)) {
        cal->self_report.reason = DVM_CAL_ZERO_REQUIRED;
        return 1;
    }
    if (req->rate_mhz <= DVM_SELF_LOW_RATE_MHZ || req->rate_mhz > DVM_SELF_MAX_RATE_MHZ) {
        cal->self_report.reason = DVM_CAL_INVALID_REFERENCE;
        return 1;
    }
    struct dvm_config cfg = {
        .request_mhz = req->rate_mhz,
        .channels = 1u << (DVM_DAC0 + channel),
        .gain = { DVM_WIRE_GAIN_X1, DVM_WIRE_GAIN_X1 },
        .dac = 128,
    };
    int ret = dvm_acquisition_configure(acquisition, &cfg, NULL);
    uint32_t fp = dvm_self_fingerprint(&cal->active[channel], channel);
    if (ret < 0 || cfg.rate_mhz <= DVM_SELF_LOW_ACTUAL_MHZ) {
        dvmwarn("cal", "self: target rate unavailable: %d\n", ret < 0 ? ret : -EINVAL);
        cal->self_report.reason = DVM_CAL_ADC_ERROR;
    } else if (fp == 0) {
        cal->self_report.reason = DVM_CAL_INVALID_COEFFICIENT;
    }
    if (cal->self_report.reason != DVM_CAL_OK) {
        int restored = dvm_acquisition_configure(acquisition, normal, NULL);
        if (restored < 0)
            return restored;
        dvm_cal_self_select(cal, normal->rate_mhz);
        return 1;
    }
    dvm_self_begin(&cal->self_job, cfg.rate_mhz, fp);
    return 0;
}

static int finish_job(struct dvm_calibration* cal,
    struct dvm_acquisition* acquisition, struct dvm_config* normal)
{
    if (cal->request.op == DVM_CMD_SELF_CAL)
        return self_finish(cal, acquisition, normal);
    return external_finish(cal, acquisition, normal);
}

/* The first phase and subsequent phases share the same ADC failure path. */
static int start_phase(struct dvm_calibration* cal,
    struct dvm_acquisition* acquisition, struct dvm_config* normal)
{
    bool self = cal->request.op == DVM_CMD_SELF_CAL;
    int ret = self ? self_step(cal, acquisition) : external_step(cal, acquisition, normal->dac);
    if (ret == 0) {
        cal->running = true;
        return 0;
    }
    dvmwarn("cal", "%s: cannot start ADC step: %d\n", self ? "self" : "ext", ret);
    fail_capture(cal, DVM_SELF_REASON_DATA);
    return finish_job(cal, acquisition, normal);
}

int dvm_cal_handler_start(struct dvm_calibration* cal,
    struct dvm_acquisition* acquisition, struct dvm_config* normal)
{
    if (cal->request.channel >= 2)
        return -EINVAL;
    int ret = cal->request.op == DVM_CMD_SELF_CAL
        ? begin_self(cal, acquisition, normal)
        : begin_external(cal);
    if (ret != 0)
        return ret;
    cal->stream_sequence = acquisition->sequence;
    return start_phase(cal, acquisition, normal);
}

/* Collection and poll use the same tick deadline. Once stopped, draining
 * waits for the ADC tail rather than the previous collection deadline.
 */
static clock_t remaining_ticks(const struct dvm_calibration* cal)
{
    uint32_t timeout_ms = CAL_TIMEOUT_MS;
    if (cal->request.op == DVM_CMD_SELF_CAL) {
        uint32_t rate = dvm_self_rate(&cal->self_job);
        uint32_t samples = cal->self_job.stage == DVM_SELF_HIGH
            ? DVM_SELF_HIGH_SAMPLES
            : DVM_SELF_LOW_SAMPLES;
        timeout_ms = DVM_SELF_DISCARD_MS + samples * 1000000u / rate + 2000;
    }
    clock_t elapsed = clock_systime_ticks() - cal->started;
    clock_t limit = MSEC2TICK(timeout_ms);
    return elapsed >= limit ? 0 : limit - elapsed;
}

int dvm_cal_timeout(const struct dvm_calibration* cal, int max_ms)
{
    if (!dvm_cal_handler_active(cal) || draining_capture(cal))
        return max_ms;
    clock_t ticks = remaining_ticks(cal);
    int ms = TICK2MSEC(ticks);
    if (ticks && !ms)
        ms = 1; /* A fractional millisecond must not turn into a busy poll. */
    return max_ms < 0 || ms < max_ms ? ms : max_ms;
}

int dvm_cal_handler_advance(struct dvm_calibration* cal,
    struct dvm_acquisition* acquisition, struct dvm_config* normal)
{
    if (!draining_capture(cal)) {
        if (remaining_ticks(cal))
            return 0;
        fail_capture(cal, DVM_SELF_REASON_DATA);
        int ret = stop_step(cal, acquisition, DVM_CAL_REJECTED);
        if (cal->request.op == DVM_CMD_SELF_CAL) {
            dvmwarn("cal", "CH%u self: ADC timeout at point %u\n",
                cal->request.channel, cal->self_job.point + 1u);
        } else {
            dvmwarn("cal", "CH%u ext: ADC timeout\n", cal->request.channel);
        }
        return ret;
    }
    if (!dvm_acquisition_drained(acquisition))
        return 0;

    /* Tail validation can reject a step after NEXT was requested. */
    bool failed = cal->request.op == DVM_CMD_SELF_CAL
        ? cal->self_job.reason != DVM_SELF_REASON_NONE
        : cal->job.report.reason != DVM_CAL_OK;
    if (cal->progress == DVM_CAL_NEXT_STEP && !failed)
        return start_phase(cal, acquisition, normal);
    return finish_job(cal, acquisition, normal);
}

int dvm_cal_handler_abort(struct dvm_calibration* cal,
    struct dvm_acquisition* acquisition, struct dvm_config* normal)
{
    int ret = dvm_acquisition_stop(acquisition);
    if (ret < 0)
        return ret;
    fail_capture(cal, DVM_SELF_REASON_DATA);
    return finish_job(cal, acquisition, normal);
}
