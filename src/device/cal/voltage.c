#include "voltage.h"

#include <limits.h>
#include <stddef.h>

#include "store.h"

#define VOLTAGE_CODE_MAX 0xffffffu
#define VOLTAGE_ZERO 0x800000u
#define VOLTAGE_UV_SCALE_SHIFT 20u
#define VOLTAGE_UV_SCALE_DENOMINATOR 15625u
#define VOLTAGE_Q32_SHIFT 32u

static int32_t voltage_signed(uint64_t magnitude, bool negative)
{
    if (negative) {
        return magnitude >= (uint64_t)INT32_MAX + 1 ? INT32_MIN : -(int32_t)magnitude;
    }

    return magnitude > INT32_MAX ? INT32_MAX : (int32_t)magnitude;
}

/* numerator / span is a magnitude in uV. Reduce 2^26 / 1000000 to
 * 2^20 / 15625 before scaling. numerator < 2^48, denominator < 2^38;
 * scaling their remainder by 2^20 therefore fits in uint64_t. Divide
 * directly when the rounded numerator fits. On wide segments split off
 * the quotient with no loss of precision before the final rounding.
 */

static int32_t voltage_ratio(uint64_t numerator, uint32_t span,
    bool negative)
{
    uint64_t denominator = (uint64_t)span * VOLTAGE_UV_SCALE_DENOMINATOR;
    uint64_t half = denominator >> 1;
    if (numerator <= (UINT64_MAX - half) >> VOLTAGE_UV_SCALE_SHIFT) {
        return voltage_signed(((numerator << VOLTAGE_UV_SCALE_SHIFT) + half) / denominator,
            negative);
    }

    uint64_t whole = numerator / denominator;
    uint64_t remainder = numerator % denominator;

    if (whole > ((uint32_t)INT32_MAX >> VOLTAGE_UV_SCALE_SHIFT)) {
        return negative ? INT32_MIN : INT32_MAX;
    }

    uint64_t magnitude = (whole << VOLTAGE_UV_SCALE_SHIFT)
        + ((remainder << VOLTAGE_UV_SCALE_SHIFT) + half) / denominator;
    return voltage_signed(magnitude, negative);
}

static int32_t voltage_default(uint8_t channel, uint8_t gain, uint32_t code,
    uint32_t zero)
{
    /* round(2.34410646 * 8 / frontend_gain * trim * 2^32).
     * Default gains are 1, 0.1, 10. Channel 0 trims are respectively
     * 0.9999946291378461, 0.9999835200564443, 1; channel 1 is untrimmed.
     * Q32 coefficient error over the whole 24-bit code domain is less
     * than 0.002 output LSB, in addition to the final half-LSB rounding.
     * The largest unsigned product is below 2^64 even with pending zero
     * near a rail. There is no per-sample division on this path.
     */

    static const uint64_t scale[] = {
        UINT64_C(80542884672), UINT64_C(805428846723), UINT64_C(8054288467)
    };
    static const uint64_t trim[] = {
        UINT64_C(80542452088), UINT64_C(805415573301)
    };

    bool negative = code < zero;
    uint32_t distance = negative ? zero - code : code - zero;
    uint64_t slope = channel == 0 && gain < 2 ? trim[gain] : scale[gain];
    uint64_t magnitude = ((uint64_t)distance * slope
                             + (UINT64_C(1) << (VOLTAGE_Q32_SHIFT - 1)))
        >> VOLTAGE_Q32_SHIFT;
    return voltage_signed(magnitude, negative);
}

static int32_t voltage_segment(uint32_t code, uint32_t low_code,
    uint32_t high_code, uint32_t low_uv,
    uint32_t high_uv)
{
    uint32_t span = high_code - low_code;
    bool negative = code < low_code;
    uint32_t distance = negative ? low_code - code : code - low_code;
    /* Negative extrapolation uses only the base segment, whose low_uv is 0. */
    uint64_t numerator = (uint64_t)low_uv * span + (uint64_t)distance * (high_uv - low_uv);
    return voltage_ratio(numerator, span, negative);
}

/* Find the two enclosing points without sorting the persistent slots.
 * The caller has already checked that code is inside the base pair.
 */
static int32_t voltage_interior(const struct dvm_cal_store* store,
    uint8_t gain, uint32_t code, struct dvm_voltage_segment* segment)
{
    uint32_t low_code = store->zero_code[gain];
    uint32_t high_code = store->reference_code[gain];
    uint32_t low_uv = 0;
    uint32_t high_uv = store->reference_uv[gain];
    for (unsigned int i = 0; i < DVM_CAL_MAX_POINTS; i++) {
        const struct dvm_cal_point* point = &store->points[i];
        if (point->gain != gain)
            continue;
        uint32_t uv = dvm_get_le32(point->uv);
        if (uv == 0 || uv >= store->reference_uv[gain])
            continue;
        uint32_t at = dvm_get_le24(point->code);
        if (at <= code && at > low_code) {
            low_code = at;
            low_uv = uv;
        } else if (at > code && at < high_code) {
            high_code = at;
            high_uv = uv;
        }
    }

    /* A malformed segment must not underflow its voltage difference. */
    if (low_uv >= high_uv) {
        low_code = store->zero_code[gain];
        high_code = store->reference_code[gain];
        low_uv = 0;
        high_uv = store->reference_uv[gain];
    }
    if (segment) {
        segment->low_code = low_code;
        segment->high_code = high_code;
        segment->low_uv = low_uv;
        segment->high_uv = high_uv;
    }
    return voltage_segment(code, low_code, high_code, low_uv, high_uv);
}

int32_t dvm_voltage_apply(const struct dvm_cal_store* store, uint8_t channel,
    uint8_t gain, uint32_t code, struct dvm_voltage_segment* segment)
{
    if (gain >= 3 || code > VOLTAGE_CODE_MAX)
        return 0;
    if (channel > DVM_CH1 || !store)
        return voltage_default(channel, gain, code, VOLTAGE_ZERO);
    if (segment && code >= segment->low_code && code < segment->high_code)
        return voltage_segment(code, segment->low_code, segment->high_code,
            segment->low_uv, segment->high_uv);

    if (store->valid_gains & (1u << gain)) {
        uint32_t zero = store->zero_code[gain];
        uint32_t high = store->reference_code[gain];
        uint32_t uv = store->reference_uv[gain];
        if (zero > 0 && zero < high && high < VOLTAGE_CODE_MAX && uv > 0 && uv <= DVM_CAL_MAX_UV) {
            /* Never cache extrapolation: it would shadow the interior curve. */
            if (code < zero || code >= high)
                return voltage_segment(code, zero, high, 0, uv);
            return voltage_interior(store, gain, code, segment);
        }
    }

    uint32_t zero = store->zero_ready ? store->pending_zero_code[gain] : 0;
    if (zero == 0 || zero >= VOLTAGE_CODE_MAX)
        zero = VOLTAGE_ZERO;
    return voltage_default(channel, gain, code, zero);
}
