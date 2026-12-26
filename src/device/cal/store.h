#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "dvm_wire.h"

#define DVM_CAL_MAX_POINTS 8

/* Each physical channel owns eight slots. uv == 0 marks an empty slot;
 * slot IDs remain stable until deleted.
 */

struct dvm_cal_point {
    uint8_t code[3];
    uint8_t uv[4];
    uint8_t gain;
};

/* Match an actual reference to its nominal point within 10%, never above
 * the board's 10 V input limit. These are point windows, not ADC limits.
 */

static inline uint32_t dvm_cal_nominal_uv(uint8_t gain)
{
    static const uint32_t nominal[] = {
        [DVM_WIRE_GAIN_X1] = 2000000u,
        [DVM_WIRE_GAIN_X0P1] = DVM_CAL_MAX_UV,
        [DVM_WIRE_GAIN_X10] = 200000u,
    };

    return gain < sizeof(nominal) / sizeof(nominal[0]) ? nominal[gain] : 0;
}

static inline bool dvm_cal_reference_matches_gain(uint32_t uv, uint8_t gain)
{
    uint32_t point = dvm_cal_nominal_uv(gain);
    return point != 0 && uv <= DVM_CAL_MAX_UV
        && uv >= point - point / 10 && uv <= point + point / 10;
}

/* External calibration for one physical input. The owner selects the
 * channel before passing this table to calibration or measurement.
 */
struct dvm_cal_store {
    uint8_t valid_gains; /* Bit per gain index. */
    bool zero_ready;
    uint32_t pending_zero_code[3]; /* Last zero round, not yet paired. */
    uint32_t zero_code[3]; /* Active zero paired with reference_code. */
    uint32_t reference_code[3];
    uint32_t az_code[3];
    uint32_t reference_uv[3];
    struct dvm_cal_point points[DVM_CAL_MAX_POINTS];
};

/* Add/replace a strictly interior point of an active zero/reference pair.
 * Replace the nearest same-channel/gain point within 1% of its nominal
 * voltage span (inclusive). Equal distances keep the lowest slot ID.
 * Preserve the supplied actual voltage; do not round to a nominal point.
 * Otherwise use the first empty slot of this channel. Return
 * the slot ID or a negative errno. Failure leaves the whole store unchanged.
 * -EINVAL: invalid context/base/order; -ERANGE: outside the base pair;
 * -ENOSPC: channel full and no close point. Delete returns 0, -ENOENT for an
 * empty slot, or -EINVAL for an invalid/mismatched context or slot ID.
 */

int dvm_cal_store_point(struct dvm_cal_store* store,
    uint8_t gain, uint32_t code, uint32_t uv);
int dvm_cal_store_delete(struct dvm_cal_store* store,
    uint8_t gain, uint8_t index);

/* gain == UINT8_MAX selects all gains in this channel. inl_only clears only
 * points. Otherwise clear the selected active pairs and points, plus the
 * channel-wide pending zeros/zero_ready bit; other active gains survive.
 * Invalid gain or NULL is a no-op. These helpers do not save.
 */

void dvm_cal_store_clear(struct dvm_cal_store* store,
    uint8_t gain, bool inl_only);

/* Load/save one physical channel. Missing files mean an empty table; a
 * read error leaves the supplied table unchanged. Older shared files are
 * not opened or changed. The service loop is the sole owner.
 */

int dvm_cal_store_load(struct dvm_cal_store* store, uint8_t channel);
int dvm_cal_store_save(const struct dvm_cal_store* store, uint8_t channel);
