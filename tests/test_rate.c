/* Real C float arithmetic is part of the existing rate-selection contract. */
#include "rate.h"

#include <assert.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

/* Independent copy of the pre-extraction ADC algorithm, not nominal rates. */
static const float legacy_periods[21] = {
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

static int legacy_resolve(float* sample_rate)
{
    float period = *sample_rate;
    period = 1000 / period;
    int odr = 0;
    for (; odr < 21; odr++) {
        if (period <= legacy_periods[odr])
            break;
    }

    if (odr == 21)
        odr = 20;

    *sample_rate = 1000 / legacy_periods[odr];
    return odr;
}

static uint32_t to_mhz(float actual)
{
    /* Match config.c, including float addition before the integer cast. */
    return (uint32_t)(actual * 1000.f + .5f);
}

static void check_legacy(float request)
{
    float expected = request;
    float actual;
    int expected_odr = legacy_resolve(&expected);
    assert(dvm_rate_resolve(request, &actual) == expected_odr);
    assert(memcmp(&actual, &expected, sizeof(actual)) == 0);
}

static void test_boundaries(void)
{
    for (unsigned int odr = 0; odr < 21; odr++) {
        float request = 1000 / legacy_periods[odr];
        check_legacy(request);
        check_legacy(nextafterf(request, 0));
        check_legacy(nextafterf(request, INFINITY));
        check_legacy(1000 / nextafterf(legacy_periods[odr], 0));
        check_legacy(1000 / nextafterf(legacy_periods[odr], INFINITY));
        uint32_t mhz = to_mhz(request);
        check_legacy((mhz - 1) / 1000.f);
        check_legacy(mhz / 1000.f);
        check_legacy((mhz + 1) / 1000.f);
    }

    /* Preserve the legacy resolver even outside the accepted DVM range. */
    const float edge[] = { 0, -0.f, -1, 1, 4.999f, 5, 50000, 100000,
        INFINITY, -INFINITY, NAN };
    for (unsigned int i = 0; i < sizeof(edge) / sizeof(edge[0]); i++)
        check_legacy(edge[i]);

    float actual;
    assert(dvm_rate_resolve(50, &actual) == 16);
    assert(to_mhz(actual) == 49960);
    assert(dvm_rate_resolve(49960 / 1000.f, &actual) == 17);
    assert(to_mhz(actual) == 20000); /* Do not silently fix requantization. */
    assert(dvm_rate_resolve(49961 / 1000.f, &actual) == 16);
    assert(to_mhz(actual) == 49960);
    assert(dvm_rate_resolve(12500, &actual) == 6);
    assert(to_mhz(actual) == 12500000);
}

static void test_dvm_requests(void)
{
    /* Exhaust every accepted integer-mHz request, not just nominal SPS. */
    for (uint32_t request = 5000; request <= 12500000; request++)
        check_legacy(request / 1000.f);
}

static void test_discovery(void)
{
    static const uint32_t expected[] = {
        59920,
        100000,
        200000,
        397500,
        500000,
        1000000,
        2500000,
        5000000,
        10000000,
        12500000,
    };
    assert(dvm_rate_count() == sizeof(expected) / sizeof(expected[0]));

    uint32_t previous = 50000;
    for (uint8_t index = 0; index < dvm_rate_count(); index++) {
        uint32_t request;
        uint32_t advertised;
        float actual;
        assert(dvm_rate_get(index, &request, &advertised) == 0);
        assert(advertised == expected[index]);
        assert(advertised > previous && advertised <= 12500000);
        assert(request > 50000 && request <= 12500000);
        assert(dvm_rate_resolve(request / 1000.f, &actual) == 15 - index);
        assert(to_mhz(actual) == advertised);
        check_legacy(request / 1000.f);
        previous = advertised;

        /* Repeated discovery has no state and yields the same canonical pair. */
        uint32_t again_request;
        uint32_t again_actual;
        assert(dvm_rate_get(index, &again_request, &again_actual) == 0);
        assert(again_request == request && again_actual == advertised);
        printf("rate[%u]: request=%u actual=%u mHz\n", index, request, advertised);
    }

    uint32_t request = 123;
    uint32_t actual = 456;
    for (unsigned int index = dvm_rate_count(); index <= UINT8_MAX; index++) {
        assert(dvm_rate_get(index, &request, &actual) == -EINVAL);
        assert(request == 123 && actual == 456);
    }

    assert(dvm_rate_get(0, NULL, &actual) == -EINVAL && actual == 456);
    assert(dvm_rate_get(0, &request, NULL) == -EINVAL && request == 123);
    assert(dvm_rate_get(0, NULL, NULL) == -EINVAL);
}

int main(void)
{
    test_boundaries();
    test_dvm_requests();
    test_discovery();
    puts("rate: legacy float boundaries, 12495001 requests and 10 targets passed");
    return 0;
}
