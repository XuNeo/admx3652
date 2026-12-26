#pragma once

#include <stdint.h>

/* Fixed SINC5 single-cycle timing, shared by ADC setup and rate discovery.
 * Resolve SPS exactly as the existing ADC setup does, including its 5 SPS
 * fallback. actual_sps must be non-NULL; the return value is the ODR field.
 * Do not feed a rounded actual rate back as a request: it can select a slower
 * ODR. For discovered targets, use the canonical request from dvm_rate_get.
 */
uint8_t dvm_rate_resolve(float request_sps, float* actual_sps);

/* Ascending targets above 50 SPS and at most 12500 SPS, excluding the
 * low-rate calibration baseline. Values use mHz, not SPS. Each canonical
 * request selects the advertised actual rate through dvm_rate_resolve.
 */
uint8_t dvm_rate_count(void);

/* Return 0 on success, -EINVAL for an invalid index or NULL output. Both
 * outputs are left unchanged on failure.
 */
int dvm_rate_get(uint8_t index, uint32_t* request_mhz, uint32_t* actual_mhz);
