#ifndef DVM_WIRE_H
#define DVM_WIRE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DVM_COMMAND_MAX 27u
#define DVM_RESPONSE_MAX 16u
#define DVM_CONFIG_SIZE 14u
#define DVM_RECORD_SIZE 5u
#define DVM_BATCH_RECORDS 64u
#define DVM_DATA_HEADER_SIZE 4u
#define DVM_COMMAND_HEADER_SIZE 2u
#define DVM_RESPONSE_HEADER_SIZE 2u
#define DVM_FCS_SIZE 2u

#define DVM_TYPE_MASK 0xc0u
#define DVM_CODE_MASK 0x3fu
#define DVM_TYPE_DATA 0x00u
#define DVM_TYPE_COMMAND 0x40u
#define DVM_TYPE_RESPONSE 0x80u
#define DVM_TYPE_EVENT 0xc0u
#define DVM_DATA_VOLTAGE 0x01u /* Record value is signed V * 2^26. */
#define DVM_DATA_GAP 0x02u /* Observed gap; count may be unknown. */

enum dvm_command {
    DVM_CMD_GET = 1,
    DVM_CMD_SET = 2,
    DVM_CMD_START = 3,
    DVM_CMD_STOP = 4,
    DVM_CMD_CALIBRATE = 5,
    DVM_CMD_GET_CALIBRATION = 6,
    DVM_CMD_GET_CAL_POINT = 7,
    DVM_CMD_MANAGE_CAL = 8,
    DVM_CMD_SELF_CAL = 9,
    DVM_CMD_GET_SELF_CAL = 10,
    DVM_CMD_CLEAR_SELF_CAL = 11,
    DVM_CMD_GET_SELF_RATES = 12,
    DVM_CMD_PAUSE_DATA = 13,
    DVM_CMD_SHELL_OPEN = 14,
    DVM_CMD_SHELL_INPUT = 15,
    DVM_CMD_SHELL_CLOSE = 16
};

enum dvm_result {
    DVM_RESULT_OK = 0,
    DVM_RESULT_INVALID = 1,
    DVM_RESULT_BUSY = 2,
    DVM_RESULT_FAILED = 3
};

enum dvm_wire_gain {
    DVM_WIRE_GAIN_X1 = 0,
    DVM_WIRE_GAIN_X0P1 = 1,
    DVM_WIRE_GAIN_X10 = 2
};

/* Logical sources. The low bit identifies the physical analog path. */
enum dvm_channel {
    DVM_CH0,
    DVM_CH1,
    DVM_AZ0,
    DVM_AZ1,
    DVM_PC0,
    DVM_PC1,
    DVM_REF0,
    DVM_REF1,
    DVM_DAC0,
    DVM_DAC1,
    DVM_GND0,
    DVM_GND1,
    DVM_CHANNEL_COUNT
};

enum dvm_cal_reason {
    DVM_CAL_OK,
    DVM_CAL_INVALID_REFERENCE,
    DVM_CAL_ZERO_REQUIRED,
    DVM_CAL_ADC_ERROR,
    DVM_CAL_UNSTABLE,
    DVM_CAL_INPUT_MISMATCH,
    DVM_CAL_STORAGE_ERROR,
    DVM_CAL_INVALID_COEFFICIENT,
    DVM_CAL_LIMITS_UNAVAILABLE = 8
};

#define DVM_CAL_ARGUMENT_SIZE 5u
#define DVM_CAL_REPORT_SIZE 10u
#define DVM_SELF_REPORT_SIZE 6u /* Reason, actual mHz (LE32), channel. */
#define DVM_CAL_SNAPSHOT_SIZE 14u
#define DVM_CAL_POINT_SIZE 8u
#define DVM_CAL_GAIN_AUTO 255u
#define DVM_CAL_DELETE 1u
#define DVM_CAL_CLEAR 2u

#define DVM_CAL_MAX_UV 10000000u

#define DVM_EVENT_STATE_CHANGED 1u
#define DVM_EVENT_SHELL_DATA 2u
#define DVM_EVENT_SHELL_CLOSED 3u
#define DVM_SHELL_INPUT_MAX 25u
#define DVM_SHELL_DATA_MAX 64u

enum dvm_parameter {
    DVM_PARAM_CHANNELS = 1,
    DVM_PARAM_RATE_MHZ = 2,
    DVM_PARAM_CH0_GAIN = 3,
    DVM_PARAM_CH1_GAIN = 4,
    DVM_PARAM_CH0_AUTO_GAIN = 5,
    DVM_PARAM_CH1_AUTO_GAIN = 6,
    DVM_PARAM_AUTO_ZERO = 7,
    DVM_PARAM_PRE_CHARGE = 8,
    DVM_PARAM_DAC_CODE = 10,
    DVM_PARAM_RAW = 11
};

#define DVM_CONFIG_CH0 (1u << 0)
#define DVM_CONFIG_CH1 (1u << 1)
#define DVM_CONFIG_RUN (1u << 2)
#define DVM_CONFIG_AGC0 (1u << 3)
#define DVM_CONFIG_AGC1 (1u << 4)
#define DVM_CONFIG_AZ (1u << 5)
#define DVM_CONFIG_PC (1u << 6)
#define DVM_CONFIG_RAW (1u << 7)

static inline uint16_t dvm_get_le16(const void* buf)
{
    const uint8_t* p = (const uint8_t*)buf;
    return (uint16_t)(p[0] | (uint16_t)p[1] << 8);
}

static inline uint32_t dvm_get_le24(const void* buf)
{
    const uint8_t* p = (const uint8_t*)buf;
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16;
}

static inline void dvm_put_le24(void* buf, uint32_t value)
{
    uint8_t* p = (uint8_t*)buf;
    p[0] = value;
    p[1] = value >> 8;
    p[2] = value >> 16;
}

static inline uint32_t dvm_get_le32(const void* buf)
{
    const uint8_t* p = (const uint8_t*)buf;
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline void dvm_put_le16(void* buf, uint16_t value)
{
    uint8_t* p = (uint8_t*)buf;
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static inline void dvm_put_le32(void* buf, uint32_t value)
{
    uint8_t* p = (uint8_t*)buf;
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

/* CRC-16/IBM-SDLC. Start update with DVM_FCS_INIT, chain over all body
 * segments, then XOR once with DVM_FCS_XOR and append low byte first.
 */

#define DVM_FCS_INIT 0xffffu
#define DVM_FCS_XOR 0xffffu

uint16_t dvm_wire_fcs16_update(uint16_t fcs, const void* buf, size_t len);
uint16_t dvm_wire_fcs16(const void* buf, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* DVM_WIRE_H */
