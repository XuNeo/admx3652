#include "adc.h"
#include "config.h"
#include "frontend.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>

static uint8_t slot_path[8];
static int flush_result;

int dvm_dac_set_value(uint8_t code)
{
    (void)code;
    return 0;
}
int dvm_adc_set_delay(dvm_adc_t* adc, bool delay)
{
    (void)adc;
    (void)delay;
    return 0;
}
void dvm_adc_chan_enable(dvm_adc_t* adc, uint8_t slot, bool enable)
{
    (void)adc;
    (void)slot;
    (void)enable;
}
void dvm_adc_slot_configure(dvm_adc_t* adc, uint8_t slot, uint8_t path)
{
    (void)adc;
    slot_path[slot] = path;
}
float dvm_adc_set_sample_rate(dvm_adc_t* adc, uint8_t slot, float request)
{
    (void)adc;
    (void)slot;
    return request == 50.f ? 49.96f : request;
}
int dvm_adc_flush_config(dvm_adc_t* adc)
{
    (void)adc;
    return flush_result;
}
void daq1000_gain_set(daq1000_chan_t ch, daq1000_gain_t gain)
{
    (void)ch;
    (void)gain;
}
void daq1000_mux_set(daq1000_chan_t ch, daq1000_mux_t mux)
{
    (void)ch;
    (void)mux;
}

static void test_adc_configuration(void)
{
    struct dvm_config cfg = dvm_default_config();
    cfg.flags = 0;
    cfg.request_mhz = 50000;

    flush_result = -EIO;
    assert(dvm_reconfigure(NULL, &cfg, NULL) == -EIO);
    assert(cfg.rate_mhz == 0 && cfg.period_ns == 0);

    flush_result = 0;
    assert(dvm_reconfigure(NULL, &cfg, NULL) == 0);
    assert(cfg.request_mhz == 50000 && cfg.rate_mhz == 49960);
    assert(cfg.period_ns >= 20016010 && cfg.period_ns <= 20016014);
}

static void test_set_boundaries(void)
{
    struct dvm_config cfg;
    const uint8_t args[] = {
        DVM_PARAM_RATE_MHZ,
        0x20,
        0xbc,
        0xbe,
        0,
        DVM_PARAM_CHANNELS,
        0x81,
        0,
        DVM_PARAM_CH0_GAIN,
        DVM_WIRE_GAIN_X10,
        DVM_PARAM_CH1_GAIN,
        DVM_WIRE_GAIN_X1,
        DVM_PARAM_CH0_AUTO_GAIN,
        0,
        DVM_PARAM_CH1_AUTO_GAIN,
        1,
        DVM_PARAM_AUTO_ZERO,
        0,
        DVM_PARAM_PRE_CHARGE,
        1,
        DVM_PARAM_DAC_CODE,
        255,
        DVM_PARAM_RAW,
        1,
    };
    assert(dvm_parse_config(&cfg, args, sizeof(args)));
    assert(cfg.request_mhz == DVM_RATE_MAX_MHZ && cfg.dac == 255);
    assert(cfg.count == 2 && cfg.scan[0] == DVM_CH0 && cfg.scan[1] == DVM_REF1);
    assert(!cfg.switched && cfg.flags == (DVM_CHANNEL_MASK | DVM_CONFIG_AGC1 | DVM_CONFIG_RAW));

    const uint8_t bad[][5] = {
        { DVM_PARAM_RATE_MHZ, 0, 0, 0 },
        { DVM_PARAM_CHANNELS, 1 },
        { DVM_PARAM_DAC_CODE },
        { DVM_PARAM_RAW, 0, DVM_PARAM_RAW, 1 },
        { 255, 1 },
    };
    const uint8_t bad_len[] = { 4, 2, 1, 4, 2 };
    for (size_t i = 0; i < sizeof(bad_len); i++)
        assert(!dvm_parse_config(&cfg, bad[i], bad_len[i]));
}

int main(void)
{
    test_adc_configuration();
    test_set_boundaries();
    struct dvm_config cfg = dvm_default_config();
    assert(dvm_plan_scan(&cfg) == 0);
    assert(cfg.count == 3 && cfg.scan[0] == DVM_CH0 && cfg.scan[1] == DVM_AZ0 && cfg.scan[2] == DVM_PC0 && cfg.switched);
    cfg = dvm_default_config();
    cfg.channels = (1u << DVM_CH0) | (1u << DVM_REF0) | (1u << DVM_DAC0);
    cfg.flags = 0;
    assert(dvm_plan_scan(&cfg) == 0 && cfg.count == 3 && cfg.switched);
    assert(cfg.scan[1] == DVM_REF0 && cfg.scan[2] == DVM_DAC0);
    cfg.channels = (1u << DVM_REF0) | (1u << DVM_DAC1);
    assert(dvm_plan_scan(&cfg) == 0 && !cfg.switched);
    cfg.channels = (1u << DVM_CHANNEL_COUNT) - 1;
    assert(dvm_plan_scan(&cfg) < 0); /* Hardware has only eight scan slots. */
    cfg.channels = 0;
    assert(dvm_plan_scan(&cfg) < 0);
    const uint8_t set[] = { DVM_PARAM_CH0_GAIN, 2, DVM_PARAM_CH0_AUTO_GAIN, 0 };
    cfg.dac = 200;
    assert(dvm_parse_config(&cfg, set, sizeof(set)));
    assert(cfg.gain[0] == 2 && !(cfg.flags & DVM_CONFIG_AGC0));
    assert(cfg.dac == 140 && cfg.channels == 1 && cfg.request_mhz == 5000);
    const uint8_t close_az[] = { DVM_PARAM_AUTO_ZERO, 0 };
    assert(dvm_parse_config(&cfg, close_az, sizeof(close_az)));
    assert(!(cfg.flags & DVM_CONFIG_PC) && cfg.count == 1);
    const uint8_t ref_dac[] = { DVM_PARAM_CHANNELS, 0x40, 0x01,
        DVM_PARAM_AUTO_ZERO, 0 };
    assert(dvm_parse_config(&cfg, ref_dac, sizeof(ref_dac)));
    assert(cfg.count == 2 && cfg.scan[0] == DVM_REF0 && cfg.scan[1] == DVM_DAC0);
    const uint8_t old_mode[] = { 9, 1 };
    assert(!dvm_parse_config(&cfg, old_mode, sizeof(old_mode)));
    const uint8_t raw[] = { DVM_PARAM_RAW, 1 };
    assert(dvm_parse_config(&cfg, raw, sizeof(raw)));
    assert(cfg.flags & DVM_CONFIG_RAW);
    assert(dvm_parse_config(&cfg, set, sizeof(set)));
    assert(!(cfg.flags & DVM_CONFIG_RAW));
    const uint8_t badraw[] = { DVM_PARAM_RAW, 2 };
    assert(!dvm_parse_config(&cfg, badraw, sizeof(badraw)));
    dvm_adc_t* hw = NULL;
    cfg = dvm_default_config();
    for (uint8_t ch = 0; ch < DVM_CHANNEL_COUNT; ch++) {
        cfg.channels = 1u << ch;
        slot_path[0] = UINT8_MAX;
        assert(dvm_reconfigure(hw, &cfg, NULL) == 0);
        assert(cfg.scan[0] == ch && slot_path[0] == (ch & 1));
    }
    puts("config: complete defaults, logical sources, scan limits and AZ dependency passed");
    return 0;
}
