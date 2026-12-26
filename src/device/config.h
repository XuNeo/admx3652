#pragma once

#include "adc.h"
#include "dvm_wire.h"

#define DVM_SCAN_SLOTS 8
#define DVM_RATE_MIN_MHZ 5000u
#define DVM_RATE_MAX_MHZ 12500000u
#define DVM_CHANNEL_MASK (DVM_CONFIG_CH0 | DVM_CONFIG_CH1)

struct dvm_config {
    uint32_t request_mhz;
    uint32_t rate_mhz;
    uint32_t period_ns;
    uint16_t channels;
    uint8_t flags;
    uint8_t gain[2];
    uint8_t dac;
    uint8_t scan[DVM_SCAN_SLOTS];
    uint8_t count;
    bool switched;
};

struct dvm_config dvm_default_config(void);
uint8_t dvm_scan_mask(const struct dvm_config* cfg);
int dvm_plan_scan(struct dvm_config* cfg);
void dvm_plan_switches(const struct dvm_config* cfg, uint8_t next[DVM_SCAN_SLOTS]);
void dvm_select_first(const struct dvm_config* cfg);
void dvm_select_source(uint8_t channel);
/* Hardware configuration is submitted only by the acquisition owner. */
int dvm_reconfigure(dvm_adc_t* adc, struct dvm_config* cfg, const struct dvm_config* previous);
bool dvm_parse_config(struct dvm_config* next, const uint8_t* args, size_t len);
