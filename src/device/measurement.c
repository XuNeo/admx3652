#include "measurement.h"
#include "cal/voltage.h"

#include <string.h>

#include "acquisition.h"
#include "cal/calibration.h"
#include "config.h"

#define ADC_MID_CODE 0x800000
#define ADC_FULL_CODE 0xffffff
#define ADC_RANGE_ERROR (1u << 30) /* AD7175 ADC_ERR in the FIFO status byte. */

void dvm_measurement_configured(struct dvm_measurement* m, const struct dvm_config* cfg)
{
    memcpy(m->next_gain, cfg->gain, sizeof(m->next_gain));
}

void dvm_measurement_clear_zero(struct dvm_measurement* m)
{
    memset(m->zero, 0, sizeof(m->zero));
}

void dvm_measurement_reset(struct dvm_measurement* m, const struct dvm_config* cfg)
{
    dvm_measurement_clear_zero(m);
    dvm_measurement_configured(m, cfg);
}

static void range_sample(struct dvm_measurement* m, const struct dvm_config* cfg,
    uint8_t ch, uint32_t code)
{
    /* Adjacent gains differ nominally by 10. The 9% wide-range entry limit
     * leaves headroom against the 99% narrow-range exit limit.
     */
    static const uint32_t enter[] = {
        [DVM_WIRE_GAIN_X0P1] = (ADC_MID_CODE - 1) * 9 / 100,
        [DVM_WIRE_GAIN_X1] = (ADC_MID_CODE - 1) * 9 / 100,
        [DVM_WIRE_GAIN_X10] = 0,
    };
    static const uint32_t leave[] = {
        [DVM_WIRE_GAIN_X0P1] = ADC_MID_CODE,
        [DVM_WIRE_GAIN_X1] = (ADC_MID_CODE - 1) * 99 / 100 + 80,
        [DVM_WIRE_GAIN_X10] = (ADC_MID_CODE - 1) * 99 / 100 + 80,
    };
    static const uint8_t down[] = { DVM_WIRE_GAIN_X0P1, DVM_WIRE_GAIN_X0P1, DVM_WIRE_GAIN_X1 };
    static const uint8_t up[] = { DVM_WIRE_GAIN_X10, DVM_WIRE_GAIN_X1, DVM_WIRE_GAIN_X10 };

    if (!(cfg->channels & (1u << ch)) || !(cfg->flags & (DVM_CONFIG_AGC0 << ch)))
        return;

    uint8_t gain = cfg->gain[ch];
    if (code > ADC_FULL_CODE) {
        /* A hardware overload overrides a pending increase from this batch. */
        if (code & ADC_RANGE_ERROR)
            m->next_gain[ch] = down[gain];
        return;
    }
    uint32_t magnitude = code >= ADC_MID_CODE ? code - ADC_MID_CODE : ADC_MID_CODE - code;
    if (magnitude > leave[gain])
        m->next_gain[ch] = down[gain];
    else if (magnitude < enter[gain] && m->next_gain[ch] == gain)
        m->next_gain[ch] = up[gain];
}

bool dvm_measurement_consume(struct dvm_measurement* m, const struct dvm_config* cfg,
    const struct dvm_calibration* cal, struct dvm_acquisition_span* span,
    bool output, bool auto_range)
{
    if (span->invalid) {
        const struct adc_msg_s* record = span->records;
        if (auto_range && record->am_channel < cfg->count) {
            uint8_t ch = cfg->scan[record->am_channel];
            if (ch <= DVM_CH1)
                range_sample(m, cfg, ch, record->am_data);
        }
        return false;
    }
    if (span->count == 0)
        return false;

    bool raw = (cfg->flags & DVM_CONFIG_RAW) != 0;
    bool az = (cfg->flags & DVM_CONFIG_AZ) != 0;
    struct dvm_voltage_segment segments[2] = { 0 };
    for (uint8_t i = 0; i < span->count; i++) {
        struct adc_msg_s* record = &span->records[i];
        uint8_t ch = cfg->scan[record->am_channel];
        uint32_t code = record->am_data;
        /* Range decisions always use uncorrected ADC headroom. */
        if (auto_range && ch <= DVM_CH1)
            range_sample(m, cfg, ch, code);
        if (!output && (raw || !az || ch < DVM_AZ0 || ch > DVM_AZ1))
            continue;
        if (raw) {
            record->am_channel = ch;
            dvm_put_le32((uint8_t*)record + 1, code);
            continue;
        }
        /* ADC rate correction precedes AZ and the device's per-range voltage map. */
        uint8_t path = ch & 1;
        uint8_t gain = cfg->gain[path];
        code = dvm_cal_correct(cal, cfg, ch, code);
        if (ch <= DVM_CH1) {
            if (az) {
                int32_t corrected = (int32_t)code - m->zero[ch];
                if (corrected < 0)
                    corrected = 0;
                if (corrected > ADC_FULL_CODE)
                    corrected = ADC_FULL_CODE;
                code = corrected;
            }
        } else if (az && ch <= DVM_AZ1) {
            uint8_t input = ch - DVM_AZ0;
            uint32_t baseline = dvm_cal_baseline(cal, cfg, input);
            m->zero[input] = (int32_t)code - (int32_t)baseline;
        }
        if (!output)
            continue;
        record->am_channel = ch;
        int32_t voltage = dvm_cal_voltage(cal, ch, gain, code,
            ch <= DVM_CH1 ? &segments[path] : NULL);
        dvm_put_le32((uint8_t*)record + 1, (uint32_t)voltage);
    }
    return output;
}
