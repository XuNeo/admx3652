#include "rate.h"

#include <errno.h>

enum {
    SINC5_ODR_COUNT = 21,
    SINC5_ODR_5 = 20,
    TARGET_FIRST_ODR = 15, /* 59.92 SPS */
    TARGET_LAST_ODR = 6, /* 12500 SPS */
};

/* Keep the original float period source and arithmetic. Replacing these
 * with nominal integer rates changes decisions at quantization boundaries.
 */
static const float t_ms_sinc5[SINC5_ODR_COUNT] = {
    0.02,
    0.024,
    0.032,
    0.036,
    0.048,
    0.056,
    0.08,
    0.1,
    0.2,
    0.4,
    1,
    2,
    1 / 0.3975,
    5,
    10,
    1000 / 59.92,
    1000 / 49.96,
    50,
    60.02,
    100,
    200,
};

uint8_t dvm_rate_resolve(float request_sps, float* actual_sps)
{
    float period = 1000 / request_sps;
    int odr = 0;
    for (; odr < SINC5_ODR_COUNT; odr++) {
        if (period <= t_ms_sinc5[odr])
            break;
    }

    if (odr == SINC5_ODR_COUNT)
        odr = SINC5_ODR_5;

    *actual_sps = 1000 / t_ms_sinc5[odr];
    return odr;
}

uint8_t dvm_rate_count(void)
{
    return TARGET_FIRST_ODR - TARGET_LAST_ODR + 1;
}

int dvm_rate_get(uint8_t index, uint32_t* request_mhz, uint32_t* actual_mhz)
{
    if (index >= dvm_rate_count() || !request_mhz || !actual_mhz)
        return -EINVAL;

    float actual = 1000 / t_ms_sinc5[TARGET_FIRST_ODR - index];
    uint32_t mhz = (uint32_t)(actual * 1000.f + .5f);

    /* For these ten targets the rounded actual is also a canonical request.
     * This is deliberately not assumed for the other ODRs (notably 49.96).
     * The discovery tests check every entry against the shared resolver.
     */
    *request_mhz = mhz;
    *actual_mhz = mhz;
    return 0;
}
