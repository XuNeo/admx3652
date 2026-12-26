#pragma once

#include <stdint.h>

struct dvm_cal_store;

/* Optional cache for successive samples of one channel/gain and one
 * immutable store snapshot. Start each batch with a zeroed segment.
 */
struct dvm_voltage_segment {
    uint32_t low_code;
    uint32_t high_code;
    uint32_t low_uv;
    uint32_t high_uv;
};

/* Convert a 24-bit ADC code, after device self calibration and AZ, to a
 * signed voltage in units of 2^-26 V (about 14.901 nV). Round to nearest,
 * ties away from zero, and saturate to INT32_MIN/INT32_MAX: [-32, 32) V.
 * External calibration has <= 0.5 LSB rounding error; the default fixed
 * point scale including board trims has < 0.502 LSB total error.
 *
 * gain: 0 = x1, 1 = x0.1, 2 = x10. NULL store means no calibration.
 * Only channels 0/1 use external calibration, pending zero or board trim;
 * all other channels use the default reference and the supplied gain.
 * Invalid gain or code outside 24 bits returns zero. The store must be a
 * validated snapshot owned by the caller; this function never changes it
 * and does no I/O, locking, self correction or AZ itself.
 */

int32_t dvm_voltage_apply(const struct dvm_cal_store* store, uint8_t channel,
    uint8_t gain, uint32_t code,
    struct dvm_voltage_segment* segment);
