#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "cal/self.h"

static enum dvm_self_progress stage(struct dvm_self_job* job, uint32_t code,
    unsigned int plus)
{
    unsigned int samples = (dvm_self_rate(job) + 4999u) / 5000u; /* 200 ms, rounded up. */
    unsigned int discard = job->discard;
    assert(discard == ((uint64_t)dvm_self_rate(job) * 100 + 999999) / 1000000);
    for (unsigned int i = 0; i < discard; i++) {
        assert(dvm_self_consume(job, 42) == DVM_SELF_COLLECTING);
    }

    assert(job->sum == 0 && job->count == 0);
    for (unsigned int i = 0; i + 1 < samples; i++) {
        assert(dvm_self_consume(job, code + (i < plus)) == DVM_SELF_COLLECTING);
    }

    assert(job->count == samples - 1);
    return dvm_self_consume(job, code + (samples - 1 < plus));
}

static struct dvm_self_table linear_table(void)
{
    struct dvm_self_table table = { .rate_mhz = 12500000, .fingerprint = 7 };
    for (unsigned int i = 0; i < DVM_SELF_POINTS; i++) {
        table.point[i].high = (1000 + 1000 * i) * 256;
        table.point[i].low = (2000 + 2000 * i) * 256;
    }

    assert(dvm_self_table_valid(&table));
    return table;
}

static void test_sample_windows(void)
{
    static const struct {
        uint32_t rate;
        unsigned int samples;
    } cases[] = {
        { 1, 1 },
        { 59920, 12 },
        { 100000, 20 },
        { 200000, 40 },
        { 397500, 80 },
        { 500000, 100 },
        { 1000000, 200 },
        { 2500000, 500 },
        { 5000000, 1000 },
        { 10000000, 2000 },
        { 12500000, 2500 },
    };
    for (unsigned int i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        struct dvm_self_job job;
        assert(dvm_self_begin(&job, cases[i].rate, 9) == DVM_SELF_COLLECTING);
        assert(stage(&job, 1000, 1) == DVM_SELF_NEXT);
        assert(job.low_before_sum == 10001);
        assert(stage(&job, 1000, 1) == DVM_SELF_NEXT);
        assert(stage(&job, 1000, 0) == DVM_SELF_NEXT);
        unsigned int n = cases[i].samples;
        assert(job.candidate.point[0].high == 1000 * 256 + (256 + n / 2) / n);
        assert(job.candidate.point[0].low == 1000 * 256 + 13);
    }
}

static void test_worker(void)
{
    struct dvm_self_job job;
    struct dvm_self_table published = linear_table();
    struct dvm_self_table before = published;
    assert(sizeof(job.candidate) == 88);
    assert(dvm_self_begin(&job, 12500000, 9) == DVM_SELF_COLLECTING);
    assert(job.point == 0 && job.stage == 0 && job.discard == 5);
    for (unsigned int i = 0; i < DVM_SELF_POINTS; i++) {
        assert(dvm_self_dac(&job) == 128 + 12 * i);
        assert(dvm_self_rate(&job) == 49960);
        uint32_t low = 100000 + i * 10000;
        assert(stage(&job, low - 2, 5) == DVM_SELF_NEXT);
        assert(job.stage == 1 && dvm_self_rate(&job) == 12500000);
        assert(job.discard == 1250);
        assert(stage(&job, low + 20, 15) == DVM_SELF_NEXT);
        assert(job.stage == 2 && dvm_self_rate(&job) == 49960);
        enum dvm_self_progress ret = stage(&job, low + 2, 0);
        assert(ret == (i == 9 ? DVM_SELF_READY : DVM_SELF_NEXT));
        assert(job.candidate.point[i].low == low * 256 + 64);
        assert(job.candidate.point[i].high == (low + 20) * 256 + 2);
        assert(memcmp(&before, &published, sizeof(published)) == 0);
    }

    assert(job.stage == DVM_SELF_DONE && dvm_self_rate(&job) == 0);
    assert(dvm_self_dac(&job) == 0);
    published = job.candidate;
    assert(published.fingerprint == 9 && dvm_self_table_valid(&published));
    assert(dvm_self_consume(&job, 42) == DVM_SELF_READY);
    assert(dvm_self_consume(&job, 0xffffff) == DVM_SELF_FAILED);
    assert(job.reason == DVM_SELF_REASON_SATURATION);
    assert(dvm_self_consume(&job, 42) == DVM_SELF_FAILED);

    assert(dvm_self_begin(&job, 50000, 0) == DVM_SELF_COLLECTING);
    assert(stage(&job, 1000, 0) == DVM_SELF_NEXT);
    /* No ad-hoc low/high difference threshold: the monotonic curve owns it. */
    assert(stage(&job, 9000000, 0) == DVM_SELF_NEXT);
    assert(stage(&job, 1000, 0) == DVM_SELF_NEXT);
    assert(stage(&job, 1000, 0) == DVM_SELF_NEXT);
    assert(stage(&job, 9000001, 0) == DVM_SELF_NEXT);
    assert(stage(&job, 1000, 0) == DVM_SELF_FAILED);
    assert(job.reason == DVM_SELF_REASON_ORDER);

    assert(dvm_self_begin(&job, 12500000, 0) == DVM_SELF_COLLECTING);
    assert(stage(&job, 0xfffffe, 0) == DVM_SELF_NEXT);
    assert(stage(&job, 0xfffffe, 0) == DVM_SELF_NEXT);
    assert(stage(&job, 0xfffffe, 0) == DVM_SELF_NEXT);
    assert(job.candidate.point[0].high == 0xfffffe00u);
    assert(job.candidate.point[0].low == 0xfffffe00u);
    assert(dvm_self_fail(&job, DVM_SELF_REASON_DATA) == DVM_SELF_FAILED);

    assert(dvm_self_begin(&job, 0, 0) == DVM_SELF_FAILED);
    assert(job.reason == DVM_SELF_REASON_RATE);
    assert(dvm_self_begin(&job, 12500001, 0) == DVM_SELF_FAILED);
    assert(dvm_self_begin(NULL, 1, 0) == DVM_SELF_FAILED);
    assert(dvm_self_consume(NULL, 1) == DVM_SELF_FAILED);
    assert(dvm_self_rate(NULL) == 0 && dvm_self_dac(NULL) == 0);
    memset(&job, 0, sizeof(job));
    assert(dvm_self_consume(&job, 1) == DVM_SELF_FAILED);
    assert(dvm_self_begin(&job, 50000, 1) == DVM_SELF_COLLECTING);
    assert(dvm_self_consume(&job, 0) == DVM_SELF_FAILED); /* Discard saturation. */
    assert(dvm_self_begin(&job, 50000, 1) == DVM_SELF_COLLECTING);
    assert(dvm_self_consume(&job, UINT32_MAX) == DVM_SELF_FAILED);
}

static uint32_t reference(const struct dvm_self_table* table, uint32_t raw)
{
    uint32_t x = raw << 8;
    unsigned int i = 0;
    while (i + 2 < 10 && x > table->point[i + 1].high) {
        i++;
    }

    long double value = table->point[i].low;
    value += ((long double)x - table->point[i].high) * (table->point[i + 1].low - table->point[i].low) / (table->point[i + 1].high - table->point[i].high);
    value = value / 256 + 0.5L;
    return value < 0 ? 0 : value > 0xffffff ? 0xffffff
                                            : (uint32_t)value;
}

static void test_apply(void)
{
    struct dvm_self_table table = linear_table();
    for (uint32_t raw = 0; raw < 50000; raw++) {
        assert(dvm_self_apply(&table, table.rate_mhz, raw) == raw * 2);
    }

    assert(dvm_self_apply(&table, table.rate_mhz, 0xffffff) == 0xffffff);
    assert(dvm_self_apply(&table, 1, 1234) == 1234);
    assert(dvm_self_apply(NULL, 1, UINT32_MAX) == 0xffffff);
    struct dvm_self_table zero = { 0 };
    assert(dvm_self_table_valid(&zero));
    assert(dvm_self_apply(&zero, 0, 42) == 42);
    zero.point[0].high = 1;
    assert(!dvm_self_table_valid(&zero));
    table.point[0].low = table.point[0].high + 128;
    table.point[1].low = table.point[1].high + 128;
    assert(dvm_self_apply(&table, table.rate_mhz, 1000) == 1001);
    table.point[0].low = table.point[0].high + 127;
    table.point[1].low = table.point[1].high + 127;
    assert(dvm_self_apply(&table, table.rate_mhz, 1000) == 1000);
    table.point[0].low = table.point[0].high - 128;
    table.point[1].low = table.point[1].high - 128;
    assert(dvm_self_apply(&table, table.rate_mhz, 1000) == 1000);
    table.point[0].low = table.point[0].high - 129;
    table.point[1].low = table.point[1].high - 129;
    assert(dvm_self_apply(&table, table.rate_mhz, 1000) == 999);

    uint32_t seed = 29;
    for (unsigned int curve = 0; curve < 100; curve++) {
        uint32_t high = 256;
        uint32_t low = 256;
        for (unsigned int i = 0; i < 10; i++) {
            seed = seed * 1664525u + 1013904223u;
            high += 1 + seed % 400000000u;
            seed = seed * 1664525u + 1013904223u;
            low += 1 + seed % 400000000u;
            table.point[i].high = high;
            table.point[i].low = low;
        }

        assert(dvm_self_table_valid(&table));
        for (unsigned int i = 0; i < 500; i++) {
            seed = seed * 1664525u + 1013904223u;
            uint32_t raw = seed & 0xffffff;
            assert(dvm_self_apply(&table, table.rate_mhz, raw) == reference(&table, raw));
        }
    }

    /* Maximal extrapolation products still fit uint64; no signed overflow. */
    for (unsigned int i = 0; i < 10; i++) {
        table.point[i].high = 0xfffff000u + i;
        table.point[i].low = 256 + i * 400000000u;
    }

    assert(dvm_self_table_valid(&table));
    assert(dvm_self_apply(&table, table.rate_mhz, 0) == 0);
    assert(dvm_self_apply(&table, table.rate_mhz, 0xffffff) == 0xffffff);
    table.point[9].high = table.point[8].high;
    assert(!dvm_self_table_valid(&table));
    assert(dvm_self_apply(&table, table.rate_mhz, 0xffffff) == 0xffffff);
    table = linear_table();
    table.point[9].low = 0xffffff00u;
    assert(!dvm_self_table_valid(&table));
    table = linear_table();
    table.rate_mhz = 12500001;
    assert(!dvm_self_table_valid(&table));
}

static void test_fingerprint(void)
{
    struct dvm_cal_store cal = { 0 };
    assert(dvm_self_fingerprint(&cal, 0) == 0);
    cal.valid_gains = 1;
    cal.zero_code[0] = 1000;
    cal.reference_code[0] = 1000000;
    cal.az_code[0] = 900;
    cal.reference_uv[0] = 2000000;

    uint32_t fp = dvm_self_fingerprint(&cal, 0);
    /* Exact legacy fingerprint: existing banks must stay active. */
    assert(fp == 0x3cab6ce7u && fp != dvm_self_fingerprint(&cal, 1));
    cal.pending_zero_code[0]++;
    cal.zero_ready = true;
    cal.reference_code[1] = 32;
    cal.valid_gains |= 6;
    dvm_put_le24(cal.points[1].code, 3000);
    dvm_put_le32(cal.points[1].uv, 4000);
    cal.points[1].gain = 1;
    assert(dvm_self_fingerprint(&cal, 0) == fp);
    cal.points[2] = cal.points[1];
    cal.points[2].gain = 0;
    assert(dvm_self_fingerprint(&cal, 0) == 0x6c5532e3u);
    memset(&cal.points[2], 0, sizeof(cal.points[2]));
    assert(dvm_self_fingerprint(&cal, 0) == fp);
    cal.reference_uv[0]++;
    assert(dvm_self_fingerprint(&cal, 0) != fp);
    cal.reference_uv[0]--;
    cal.az_code[0]++;
    assert(dvm_self_fingerprint(&cal, 0) != fp);
    cal.az_code[0]--;
    cal.zero_code[0]++;
    assert(dvm_self_fingerprint(&cal, 0) != fp);
    cal.zero_code[0]--;
    cal.reference_code[0]++;
    assert(dvm_self_fingerprint(&cal, 0) != fp);
    cal.valid_gains &= ~1u;
    assert(dvm_self_fingerprint(&cal, 0) == 0);
    assert(dvm_self_fingerprint(NULL, 0) == 0);
    assert(dvm_self_fingerprint(&cal, 2) == 0);
}

int main(void)
{
    test_sample_windows();
    test_worker();
    test_apply();
    test_fingerprint();
    struct dvm_self_table table = linear_table();
    volatile uint32_t sink = 0;
    clock_t started = clock();
    for (unsigned int i = 0; i < 1000000; i++) {
        sink ^= dvm_self_apply(&table, table.rate_mhz, i & 0xffffff);
    }

    printf("self: PASS; job=%zuB; host apply 1000000=%0.3f CPU seconds (%u)\n",
        sizeof(struct dvm_self_job), (double)(clock() - started) / CLOCKS_PER_SEC,
        sink);
    return 0;
}
