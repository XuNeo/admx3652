#include "tables.h"

#include "log.h"
#include "self_store.h"

#include <errno.h>
#include <string.h>

int dvm_cal_load(struct dvm_calibration* cal)
{
    int ret = 0;
    for (uint8_t channel = 0; channel < 2; channel++) {
        int loaded = dvm_cal_store_load(&cal->active[channel], channel);
        cal->storage_ready[channel] = loaded == 0;
        if (loaded < 0) {
            dvmwarn("cal", "CH%u: external calibration storage unavailable: %d\n", channel, loaded);
            if (ret == 0)
                ret = loaded;
        }
    }
    cal->selected_rate = 0;
    memset(cal->self, 0, sizeof(cal->self));
    memset(cal->self_storage_ready, 0, sizeof(cal->self_storage_ready));
    dvm_cal_self_refresh(cal);
    return ret;
}

int dvm_cal_snapshot(const struct dvm_calibration* cal,
    uint8_t channel, uint8_t gain, uint8_t* body)
{
    if (channel >= 2 || gain >= 3)
        return -EINVAL;
    if (!cal->storage_ready[channel])
        return -EIO;
    const struct dvm_cal_store* active = &cal->active[channel];
    bool valid = (active->valid_gains & (1u << gain)) != 0;
    bool zero = valid || active->zero_ready;
    memset(body, 0, DVM_CAL_SNAPSHOT_SIZE);
    body[0] = zero | (valid << 1);
    if (zero) {
        uint32_t code = valid ? active->zero_code[gain]
                              : active->pending_zero_code[gain];
        dvm_put_le24(body + 1, code);
    }
    if (valid) {
        dvm_put_le24(body + 4, active->reference_code[gain]);
        dvm_put_le32(body + 7, active->reference_uv[gain]);
        dvm_put_le24(body + 11, active->az_code[gain]);
    }
    return 0;
}

int dvm_cal_point(const struct dvm_calibration* cal,
    uint8_t channel, uint8_t gain, uint8_t slot,
    uint8_t* body)
{
    if (channel >= 2 || gain >= 3 || slot >= DVM_CAL_MAX_POINTS)
        return -EINVAL;
    if (!cal->storage_ready[channel])
        return -EIO;
    const struct dvm_cal_point* point = &cal->active[channel].points[slot];
    memset(body, 0, DVM_CAL_POINT_SIZE);
    if (dvm_get_le32(point->uv) != 0 && point->gain == gain) {
        memcpy(body, point, DVM_CAL_POINT_SIZE);
        body[DVM_CAL_POINT_SIZE - 1] = channel | (gain << 1);
    }
    return 0;
}

/* Calibration, point deletion and clear all publish the same candidate.
 * A sync/rename error leaves the durable result uncertain. Reload before
 * reporting it, then recheck the self table against the actual x1 base.
 */
int dvm_cal_save_external(struct dvm_calibration* cal, uint8_t channel)
{
    const struct dvm_cal_store* next = &cal->job.candidate;
    int ret = dvm_cal_store_save(next, channel);
    if (ret < 0)
        cal->storage_ready[channel] = dvm_cal_store_load(&cal->active[channel], channel) == 0;
    else
        memcpy(&cal->active[channel], next, sizeof(*next));
    dvm_cal_self_refresh(cal);
    return ret;
}

int dvm_cal_manage(struct dvm_calibration* cal, uint8_t channel,
    uint8_t gain, uint8_t action, uint8_t value)
{
    if (channel >= 2 || (gain >= 3 && gain != DVM_CAL_GAIN_AUTO))
        return -EINVAL;
    if (action != DVM_CAL_DELETE && (action != DVM_CAL_CLEAR || value > 1))
        return -EINVAL;
    if (!cal->storage_ready[channel])
        return -EIO;
    struct dvm_cal_store* next = &cal->job.candidate;
    memcpy(next, &cal->active[channel], sizeof(*next));
    if (action == DVM_CAL_DELETE) {
        int ret = dvm_cal_store_delete(next, gain, value);
        if (ret < 0)
            return ret;
    } else {
        dvm_cal_store_clear(next, gain, value != 0);
    }
    return dvm_cal_save_external(cal, channel);
}

static int self_load_selected(struct dvm_calibration* cal, uint8_t channel)
{
    int ret = dvm_self_store_load(&cal->self[channel], channel, cal->selected_rate);
    cal->self_storage_ready[channel] = ret == 0;
    return ret;
}

bool dvm_cal_self_available(struct dvm_calibration* cal, uint8_t channel)
{
    if (!cal->self_storage_ready[channel]) {
        /* Retry through the store's full validation; retained RAM is not proof
         * that a complete record is still available on disk.
         */
        self_load_selected(cal, channel);
        dvm_cal_self_refresh(cal);
    }
    return cal->self_storage_ready[channel];
}

static bool self_matches(const struct dvm_calibration* cal, uint8_t channel,
    const struct dvm_self_table* table)
{
    return cal->storage_ready[channel] && (cal->active[channel].valid_gains & 1)
        && table->rate_mhz && table->fingerprint == dvm_self_fingerprint(&cal->active[channel], channel);
}

void dvm_cal_self_refresh(struct dvm_calibration* cal)
{
    for (uint8_t ch = 0; ch < 2; ch++) {
        const struct dvm_self_table* table = &cal->self[ch];
        cal->self_valid[ch] = cal->self_storage_ready[ch]
            && table->rate_mhz == cal->selected_rate && self_matches(cal, ch, table);
    }
}

int dvm_cal_self_select(struct dvm_calibration* cal, uint32_t actual_mhz)
{
    int result = 0;
    cal->selected_rate = actual_mhz;
    for (uint8_t ch = 0; ch < 2; ch++) {
        int ret = self_load_selected(cal, ch);
        if (ret < 0 && result == 0)
            result = ret;
    }
    dvm_cal_self_refresh(cal);
    return result;
}

int dvm_cal_self_snapshot(struct dvm_calibration* cal,
    uint8_t channel, uint32_t rate_mhz,
    uint8_t slot, uint8_t* body)
{
    bool metadata = slot == UINT8_MAX;
    if (channel >= 2 || (!metadata && slot >= DVM_SELF_POINTS))
        return -EINVAL;
    if (cal->running)
        return -EBUSY;
    const struct dvm_self_table* table = &cal->self[channel];
    bool on_disk = rate_mhz && rate_mhz != cal->selected_rate;
    if (on_disk) {
        int ret = dvm_self_store_load(&cal->self_job.candidate, channel, rate_mhz);
        if (ret < 0)
            return ret;
        table = &cal->self_job.candidate;
    } else if (!dvm_cal_self_available(cal, channel)) {
        return -EIO;
    }
    if (metadata) {
        memset(body, 0, DVM_CAL_SNAPSHOT_SIZE);
        dvm_put_le32(body, table->rate_mhz);
        dvm_put_le32(body + 4, table->fingerprint);
        body[8] = on_disk ? self_matches(cal, channel, table) : cal->self_valid[channel];
        body[9] = table->rate_mhz ? DVM_SELF_POINTS : 0;
    } else {
        memset(body, 0, DVM_CAL_POINT_SIZE);
        if (table->rate_mhz) {
            dvm_put_le32(body, table->point[slot].high);
            dvm_put_le32(body + 4, table->point[slot].low);
        }
    }
    return 0;
}

int dvm_cal_self_clear(struct dvm_calibration* cal, uint8_t channel,
    uint32_t rate_mhz)
{
    if (channel >= 2)
        return -EINVAL;
    if (cal->running)
        return -EBUSY;
    int ret = dvm_self_store_clear(channel, rate_mhz);
    if (ret < 0) {
        /* Invalid rates never modify storage. Other failures require
         * revalidating the selected rate before using a cached table.
         */
        if (ret != -EINVAL && cal->self_storage_ready[channel]) {
            self_load_selected(cal, channel);
            dvm_cal_self_refresh(cal);
        }
        return ret;
    }
    if (rate_mhz == 0 || rate_mhz == cal->selected_rate) {
        memset(&cal->self[channel], 0, sizeof(cal->self[channel]));
        cal->self_storage_ready[channel] = true;
        dvm_cal_self_refresh(cal);
    }
    return 0;
}
