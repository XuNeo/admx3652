#include "calibration.h"

#include "acquisition.h"
#include "config.h"
#include "handler.h"
#include "local.h"
#include "log.h"
#include "rate.h"
#include "tables.h"
#include "voltage.h"

#include <errno.h>

static int query(struct dvm_calibration* cal, const struct dvm_cal_request* req,
    uint8_t* body, uint8_t* size)
{
    int ret;
    uint8_t len = DVM_CAL_SNAPSHOT_SIZE;
    switch (req->op) {
    case DVM_CMD_GET_CALIBRATION:
        ret = dvm_cal_snapshot(cal, req->channel, req->gain, body);
        break;
    case DVM_CMD_GET_CAL_POINT:
        ret = dvm_cal_point(cal, req->channel, req->gain, req->value, body);
        len = DVM_CAL_POINT_SIZE;
        break;
    case DVM_CMD_GET_SELF_CAL:
        ret = dvm_cal_self_snapshot(cal, req->channel, req->rate_mhz,
            req->value, body);
        if (req->value != UINT8_MAX)
            len = DVM_CAL_POINT_SIZE;
        break;
    default:
        return -EINVAL;
    }
    *size = ret == 0 ? len : 0;
    return ret;
}

int dvm_cal_submit(struct dvm_calibration* cal, uint8_t op,
    const uint8_t* args, uint8_t len, uint8_t* body, uint8_t* size)
{
    *size = 0;
    if (cal->request.op)
        return -EBUSY;

    struct dvm_cal_request req = { .op = op, .gain = DVM_CAL_GAIN_AUTO };
    switch (op) {
    case DVM_CMD_GET_SELF_RATES: {
        uint32_t request;
        uint32_t actual;
        if (len != 1)
            return -EINVAL;
        int ret = dvm_rate_get(args[0], &request, &actual);
        if (ret == 0) {
            body[0] = dvm_rate_count();
            dvm_put_le32(body + 1, request);
            dvm_put_le32(body + 5, actual);
            *size = 9;
        }
        return ret;
    }
    case DVM_CMD_GET_CALIBRATION:
    case DVM_CMD_GET_CAL_POINT:
        if (len != (op == DVM_CMD_GET_CALIBRATION ? 2 : 3))
            return -EINVAL;
        req.channel = args[0];
        req.gain = args[1];
        if (op == DVM_CMD_GET_CAL_POINT)
            req.value = args[2];
        return query(cal, &req, body, size);
    case DVM_CMD_GET_SELF_CAL:
        if (len != 2 && len != 6)
            return -EINVAL;
        req.channel = args[0];
        req.value = args[1];
        if (len == 6)
            req.rate_mhz = dvm_get_le32(args + 2);
        return query(cal, &req, body, size);
    case DVM_CMD_CALIBRATE:
        if (len != DVM_CAL_ARGUMENT_SIZE && len != DVM_CAL_ARGUMENT_SIZE + 1)
            return -EINVAL;
        req.reference_uv = dvm_get_le32(args + 1);
        if (len == DVM_CAL_ARGUMENT_SIZE + 1)
            req.gain = args[5];
        break;
    case DVM_CMD_SELF_CAL:
        if (len != DVM_CAL_ARGUMENT_SIZE)
            return -EINVAL;
        req.rate_mhz = dvm_get_le32(args + 1);
        break;
    case DVM_CMD_CLEAR_SELF_CAL:
        if (len != 1 && len != DVM_CAL_ARGUMENT_SIZE)
            return -EINVAL;
        if (len == DVM_CAL_ARGUMENT_SIZE)
            req.rate_mhz = dvm_get_le32(args + 1);
        break;
    case DVM_CMD_MANAGE_CAL:
        if (len != 4)
            return -EINVAL;
        req.gain = args[1];
        req.action = args[2];
        req.value = args[3];
        break;
    default:
        return -EINVAL;
    }
    req.channel = args[0];
    if (req.channel >= 2)
        return -EINVAL;
#ifdef CONFIG_NSH_LIBRARY
    if (!dvm_cal_reserve_uart())
        return -EBUSY;
#endif
    cal->request = req;
    cal->local = false;
    return 1;
}

#ifdef CONFIG_NSH_LIBRARY
int dvm_cal_take_local(struct dvm_calibration* cal)
{
    struct dvm_cal_request req;
    if (cal->request.op || !dvm_cal_local_request(&req))
        return 0;

    switch (req.op) {
    case DVM_CMD_CALIBRATE:
    case DVM_CMD_SELF_CAL:
    case DVM_CMD_CLEAR_SELF_CAL:
    case DVM_CMD_MANAGE_CAL:
        cal->request = req;
        cal->local = true;
        return 1;
    default: {
        uint8_t body[DVM_CAL_SNAPSHOT_SIZE];
        uint8_t size = 0;
        int ret = query(cal, &req, body, &size);
        dvm_cal_local_reply(ret, size ? body : NULL, size);
        return 0;
    }
    }
}
#endif

int dvm_cal_step(struct dvm_calibration* cal,
    struct dvm_acquisition* acquisition, struct dvm_config* config)
{
    if (dvm_cal_handler_active(cal))
        return dvm_cal_handler_advance(cal, acquisition, config);

    const struct dvm_cal_request* req = &cal->request;
    switch (req->op) {
    case DVM_CMD_CALIBRATE:
    case DVM_CMD_SELF_CAL:
        return dvm_cal_handler_start(cal, acquisition, config);
    case DVM_CMD_CLEAR_SELF_CAL:
        cal->result = dvm_cal_self_clear(cal, req->channel, req->rate_mhz);
        return 1;
    case DVM_CMD_MANAGE_CAL:
        cal->result = dvm_cal_manage(cal, req->channel, req->gain, req->action, req->value);
        dvm_acquisition_reset(acquisition, dvm_scan_mask(config));
        return 1;
    default:
        return -EINVAL;
    }
}

int dvm_cal_finish(struct dvm_calibration* cal, uint8_t* body, uint8_t* size,
    bool* local, bool* replay)
{
    uint8_t op = cal->request.op;
    *local = cal->local;
    *size = 0;
    *replay = false;
    cal->request.op = 0;
    if (op == DVM_CMD_CALIBRATE || op == DVM_CMD_SELF_CAL) {
        const struct dvm_cal_report* report = op == DVM_CMD_SELF_CAL ? &cal->self_report : &cal->job.report;
        int status = DVM_RESULT_FAILED;
        if (report->reason == DVM_CAL_OK)
            status = DVM_RESULT_OK;
        else if (report->reason == DVM_CAL_INVALID_REFERENCE)
            status = DVM_RESULT_INVALID;
        if (!*local) {
            *replay = true;
            body[0] = report->reason;
            if (op == DVM_CMD_SELF_CAL) {
                uint32_t rate = status == DVM_RESULT_OK ? cal->self_job.candidate.rate_mhz : 0;
                dvm_put_le32(body + 1, rate);
                body[5] = cal->request.channel;
                *size = DVM_SELF_REPORT_SIZE;
            } else {
                dvm_put_le32(body + 1, report->raw_code[0]);
                dvm_put_le32(body + 5, report->raw_code[1]);
                body[9] = report->context;
                *size = DVM_CAL_REPORT_SIZE;
            }
        }
#ifdef CONFIG_NSH_LIBRARY
        dvm_cal_complete(report);
#endif
        return status;
    }

    *replay = !*local && cal->result == 0;
#ifdef CONFIG_NSH_LIBRARY
    if (*local)
        dvm_cal_local_reply(cal->result, NULL, 0);
    else
        dvm_cal_complete(NULL);
#endif
    if (cal->result == 0)
        return DVM_RESULT_OK;
    if (cal->result == -EINVAL || (op == DVM_CMD_MANAGE_CAL && cal->result == -ENOENT))
        return DVM_RESULT_INVALID;
    return DVM_RESULT_FAILED;
}

int dvm_cal_abort(struct dvm_calibration* cal,
    struct dvm_acquisition* acquisition, struct dvm_config* config, int error)
{
    if (!dvm_cal_handler_active(cal))
        return error;
    dvmwarn("cal", "CH%u %s: ADC I/O error: %d\n", cal->request.channel,
        cal->request.op == DVM_CMD_SELF_CAL ? "self" : "ext", error);
    return dvm_cal_handler_abort(cal, acquisition, config);
}

void dvm_cal_select(struct dvm_calibration* cal, uint32_t actual_mhz)
{
    int ret = dvm_cal_self_select(cal, actual_mhz);
    if (ret < 0)
        dvmwarn("cal", "self calibration unavailable at %lu mHz: %d\n",
            (unsigned long)actual_mhz, ret);
}

uint32_t dvm_cal_correct(const struct dvm_calibration* cal, const struct dvm_config* config,
    uint8_t logical_channel, uint32_t code)
{
    uint8_t path = logical_channel & 1;
    uint8_t gain = config->gain[path];
    bool calibrated = cal->active[path].zero_ready
        || (cal->active[path].valid_gains & (1u << gain));
    bool correct_source = logical_channel <= DVM_PC1 || logical_channel >= DVM_DAC0;
    if (cal->self_valid[path] && correct_source && calibrated)
        return dvm_self_apply(&cal->self[path], config->rate_mhz, code);
    return code;
}

uint32_t dvm_cal_baseline(const struct dvm_calibration* cal, const struct dvm_config* config,
    uint8_t input)
{
    uint8_t gain = config->gain[input];
    if (!cal->storage_ready[input])
        return 0x800000;
    if ((config->channels & (1u << input))
        && (cal->active[input].valid_gains & (1u << gain)))
        return cal->active[input].az_code[gain];
    if (cal->active[input].zero_ready)
        return cal->active[input].pending_zero_code[gain];
    return 0x800000;
}

int32_t dvm_cal_voltage(const struct dvm_calibration* cal, uint8_t ch, uint8_t gain,
    uint32_t code, struct dvm_voltage_segment* segment)
{
    const struct dvm_cal_store* store = ch < 2 && cal->storage_ready[ch] ? &cal->active[ch] : NULL;
    return dvm_voltage_apply(store, ch, gain, code, segment);
}
