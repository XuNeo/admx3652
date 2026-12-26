#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

typedef struct dvm_adc_s dvm_adc_t;

/* Only for the existing analog mux timing, not data delivery. */
typedef void (*dvm_adc_early_cb_t)(uint8_t slot);

int dvm_adc_initialize(dvm_adc_t** out);
void dvm_adc_deinitialize(dvm_adc_t* adc);
int dvm_adc_fd(const dvm_adc_t* adc);
ssize_t dvm_adc_read(dvm_adc_t* adc, void* buf, size_t bytes);
int dvm_adc_reset_fifo(dvm_adc_t* adc);
int dvm_adc_start(dvm_adc_t* adc, dvm_adc_early_cb_t early_cb);
int dvm_adc_stop(dvm_adc_t* adc);
int dvm_adc_set_delay(dvm_adc_t* adc, bool delay);
void dvm_adc_chan_enable(dvm_adc_t* adc, uint8_t slot, bool enable);
void dvm_adc_slot_configure(dvm_adc_t* adc, uint8_t slot, uint8_t path);
float dvm_adc_set_sample_rate(dvm_adc_t* adc, uint8_t slot, float request);
int dvm_adc_flush_config(dvm_adc_t* adc);
