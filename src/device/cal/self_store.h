#pragma once

#include "self.h"

/* Sole service owner, independent per-channel LittleFS A/B banks. Exact
 * actual-rate lookup only; unknown/missing rates load as all-zero tables.
 * Errors leave output unchanged. Fingerprint-invalid tables stay on disk.
 * Legacy single-table A/B records are read only when neither bank exists;
 * the first bank write migrates their matching rate without deleting them.
 * Save requires a valid nonzero discovered rate. Clear rate 0 means all;
 * clear of an unknown nonzero rate fails. No external calibration writes.
 */
int dvm_self_store_load(struct dvm_self_table* table, uint8_t channel,
    uint32_t actual_mhz);
int dvm_self_store_save(const struct dvm_self_table* table, uint8_t channel);
int dvm_self_store_clear(uint8_t channel, uint32_t actual_mhz);
