#include "config.h"

#include <errno.h>
#include <unistd.h>

#include "adc.h"
#include "dac.h"
#include "frontend.h"

_Static_assert((int)DAQ1000_GAIN_x1 == DVM_WIRE_GAIN_X1
        && (int)DAQ1000_GAIN_x0P1 == DVM_WIRE_GAIN_X0P1
        && (int)DAQ1000_GAIN_x10 == DVM_WIRE_GAIN_X10,
    "front-end gain indices must match the instrument configuration");

struct dvm_config dvm_default_config(void)
{
    return (struct dvm_config) {
        .request_mhz = 5000,
        .channels = 1u << DVM_CH0,
        .flags = DVM_CONFIG_AGC0 | DVM_CONFIG_AGC1 | DVM_CONFIG_AZ | DVM_CONFIG_PC,
        .gain = { DVM_WIRE_GAIN_X0P1, DVM_WIRE_GAIN_X0P1 },
        .dac = 140,
    };
}

uint8_t dvm_scan_mask(const struct dvm_config* cfg)
{
    return (1u << cfg->count) - 1;
}

void dvm_select_source(uint8_t channel)
{
    static const daq1000_mux_t mux[] = {
        DAQ1000_MUX_INPUT,
        DAQ1000_MUX_REF_GND,
        DAQ1000_MUX_PRECHARGE,
        DAQ1000_MUX_REF,
        DAQ1000_MUX_DAC,
        DAQ1000_MUX_REF_GND,
    };
    daq1000_mux_set(channel & 1, mux[channel / 2]);
}

void dvm_select_first(const struct dvm_config* cfg)
{
    /* Set each path to its first conversion before starting the scan. */
    for (int slot = cfg->count - 1; slot >= 0; slot--)
        dvm_select_source(cfg->scan[slot]);
}

/* At DRDY the completed slot frees its analog path. Precompute the next
 * source on that path once per start, including wrap to the first slot.
 */
void dvm_plan_switches(const struct dvm_config* cfg, uint8_t next[DVM_SCAN_SLOTS])
{
    for (uint8_t slot = 0; slot < cfg->count; slot++) {
        uint8_t i = slot;
        do {
            if (++i == cfg->count)
                i = 0;
        } while ((cfg->scan[i] ^ cfg->scan[slot]) & 1);
        next[slot] = cfg->scan[i];
    }
}

int dvm_plan_scan(struct dvm_config* cfg)
{
    uint16_t mask = cfg->channels;
    if (!mask || mask >= (1u << DVM_CHANNEL_COUNT))
        return -EINVAL;
    if (cfg->flags & DVM_CONFIG_AZ)
        mask |= (mask & 3u) << DVM_AZ0;
    else
        cfg->flags &= ~DVM_CONFIG_PC;
    if (cfg->flags & DVM_CONFIG_PC)
        mask |= (mask & 3u) << DVM_PC0;

    cfg->count = 0;
    cfg->switched = false;
    uint8_t paths = 0;
    for (unsigned int ch = 0; ch < DVM_CHANNEL_COUNT; ch++) {
        if (!(mask & (1u << ch)))
            continue;
        if (cfg->count == sizeof(cfg->scan))
            return -E2BIG;
        cfg->scan[cfg->count++] = ch;
        uint8_t path = 1u << (ch & 1);
        cfg->switched |= (paths & path) != 0;
        paths |= path;
    }
    cfg->flags = (cfg->flags & ~DVM_CHANNEL_MASK) | paths;
    return 0;
}

int dvm_reconfigure(dvm_adc_t* adc, struct dvm_config* cfg, const struct dvm_config* previous)
{
    int ret = dvm_plan_scan(cfg);
    if (ret < 0)
        return ret;
    /* CONFIG gates the old DRDY callback before DAC, gain or MUX writes. */
    ret = dvm_adc_set_delay(adc, cfg->switched);
    if (ret < 0)
        return ret;
    if (!previous || cfg->dac != previous->dac) {
        ret = dvm_dac_set_value(cfg->dac);
        if (ret < 0)
            return ret;
    }
    for (int path = 0; path < 2; path++) {
        if (!previous || cfg->gain[path] != previous->gain[path])
            daq1000_gain_set(path, cfg->gain[path]);
    }
    /* Each hardware slot maps directly to one logical source. */
    bool rate_changed = !previous || cfg->request_mhz != previous->request_mhz;
    float rate = previous ? previous->rate_mhz / 1000.f : 0;
    for (unsigned int slot = 0; slot < sizeof(cfg->scan); slot++) {
        bool enabled = slot < cfg->count;
        dvm_adc_chan_enable(adc, slot, enabled);
        if (!enabled)
            continue;
        bool new_slot = !previous || slot >= previous->count;
        if (new_slot || ((cfg->scan[slot] ^ previous->scan[slot]) & 1))
            dvm_adc_slot_configure(adc, slot, cfg->scan[slot] & 1);
        if (new_slot || rate_changed)
            rate = dvm_adc_set_sample_rate(adc, slot, cfg->request_mhz / 1000.f);
    }
    ret = dvm_adc_flush_config(adc);
    if (ret < 0)
        return ret;
    dvm_select_first(cfg);
    cfg->rate_mhz = (uint32_t)(rate * 1000.f + .5f);
    float delay_ns = cfg->switched ? 1000000.f : 0;
    float slot_ns = 1.e9f / rate + delay_ns;
    cfg->period_ns = (uint32_t)(slot_ns * cfg->count + .5f);
    usleep(5000);
    return 0;
}

static bool set_param(struct dvm_config* cfg, uint8_t param, uint32_t value)
{
    uint8_t bit;
    switch (param) {
    case DVM_PARAM_CHANNELS:
        if (!value || value >= (1u << DVM_CHANNEL_COUNT))
            return false;
        cfg->channels = value;
        return true;
    case DVM_PARAM_RATE_MHZ:
        if (value < DVM_RATE_MIN_MHZ || value > DVM_RATE_MAX_MHZ)
            return false;
        cfg->request_mhz = value;
        return true;
    case DVM_PARAM_CH0_GAIN:
    case DVM_PARAM_CH1_GAIN:
        if (value > DVM_WIRE_GAIN_X10)
            return false;
        cfg->gain[param - DVM_PARAM_CH0_GAIN] = value;
        return true;
    case DVM_PARAM_CH0_AUTO_GAIN:
    case DVM_PARAM_CH1_AUTO_GAIN:
    case DVM_PARAM_AUTO_ZERO:
    case DVM_PARAM_PRE_CHARGE:
        bit = DVM_CONFIG_AGC0 << (param - DVM_PARAM_CH0_AUTO_GAIN);
        break;
    case DVM_PARAM_RAW:
        bit = DVM_CONFIG_RAW;
        break;
    case DVM_PARAM_DAC_CODE:
        if (value > 255)
            return false;
        cfg->dac = value;
        return true;
    default:
        return false;
    }
    if (value > 1)
        return false;
    cfg->flags = value ? cfg->flags | bit : cfg->flags & ~bit;
    return true;
}

bool dvm_parse_config(struct dvm_config* next, const uint8_t* p, size_t len)
{
    unsigned int seen = 0;
    *next = dvm_default_config();
    while (len) {
        uint8_t param = *p++;
        len--;
        if (param < DVM_PARAM_CHANNELS || param > DVM_PARAM_RAW)
            return false;
        unsigned int bit = 1u << param;
        if (seen & bit)
            return false;

        size_t width = 1;
        if (param == DVM_PARAM_RATE_MHZ)
            width = 4;
        else if (param == DVM_PARAM_CHANNELS)
            width = 2;
        if (len < width)
            return false;

        uint32_t value = *p;
        if (width == 4)
            value = dvm_get_le32(p);
        else if (width == 2)
            value = dvm_get_le16(p);
        if (!set_param(next, param, value))
            return false;
        seen |= bit;
        p += width;
        len -= width;
    }
    return seen && dvm_plan_scan(next) == 0;
}
