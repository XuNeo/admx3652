#pragma once

#include "self.h"
#include <stddef.h>

/* Private to the two stores. The sole service loop calls them synchronously;
 * no caller's input or output may alias this scratch or retain a view of it.
 */

union dvm_cal_store_scratch {
    uint8_t bytes[137];
    struct dvm_self_table table;
};

extern union dvm_cal_store_scratch g_dvm_cal_store_scratch;

#define DVM_STORE_DIR "/data"
#define DVM_STORE_EMPTY 2

int dvm_store_mount(void);
int dvm_store_read(int fd, void* buffer, size_t size);
int dvm_store_eof(int fd);
int dvm_store_close(int fd, int result);

/* Only ENOENT from open means absent. Reject stale corruption and sequences
 * other than adjacent generations, including at uint32_t wraparound.
 */
int dvm_store_latest(int first, uint32_t seq0, int second, uint32_t seq1);

/* Write and sync one chunk from the shared scratch. The format owner must
 * verify the complete temporary file before publishing to the stale slot.
 */
int dvm_store_stage(const char* path, size_t size, bool first);
int dvm_store_publish(const char* temp, const char* target);
