#include "dvm_wire.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr)                                                    \
    do {                                                               \
        if (!(expr)) {                                                 \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); \
            exit(EXIT_FAILURE);                                        \
        }                                                              \
    } while (0)

static const uint8_t command[] = { 0x41, 0x7e };
static const uint8_t calibration[] = { 0x45, 0x7e, 0, 0x3e, 0x0d, 0x03, 0 };
static const uint8_t response[] = { 0x80, 0x7d };
static const uint8_t shell_closed[] = { 0xc3 };
static const uint8_t event[] = {
    0xc1, 0x2a, 0x0f, 0x09, 0x7d, 0x03, 0x00, 0x20, 0xbc, 0xbe, 0x00,
    0x80, 0x38, 0x01, 0x00
};
static const uint8_t data[] = {
    0x02, 0x2a, 0xfe, 0xff, 0x01, 0x7e, 0x7d, 0xff, 0x00,
    0x00, 0x01, 0x00, 0x80, 0x00
};

static void golden(void)
{
    CHECK(dvm_wire_fcs16("123456789", 9) == 0x906e);
    CHECK(dvm_wire_fcs16(NULL, 0) == 0);
    CHECK(dvm_wire_fcs16(command, sizeof(command)) == 0xca00);
    CHECK(sizeof(calibration) == DVM_COMMAND_HEADER_SIZE + DVM_CAL_ARGUMENT_SIZE);
    CHECK(dvm_wire_fcs16(calibration, sizeof(calibration)) == 0x70d1);
    CHECK(dvm_wire_fcs16(response, sizeof(response)) == 0x2be9);
    CHECK(shell_closed[0] == (DVM_TYPE_EVENT | DVM_EVENT_SHELL_CLOSED));
    CHECK(dvm_wire_fcs16(shell_closed, sizeof(shell_closed)) == 0x04ef);
    CHECK(dvm_wire_fcs16(event, sizeof(event)) == 0x9800);
    CHECK(dvm_wire_fcs16(data, sizeof(data)) == 0xe812);
}

static void bounds(void)
{
    uint8_t buf[] = { 0xff, 0, 0, 0, 0, 0xff };

    dvm_put_le16(buf + 1, 0x7d7e);
    CHECK(memcmp(buf, "\xff\x7e\x7d\0\0\xff", sizeof(buf)) == 0);
    CHECK(dvm_get_le16(buf + 1) == 0x7d7e);
    dvm_put_le32(buf + 1, UINT32_C(0x80345600));
    CHECK(memcmp(buf, "\xff\x00\x56\x34\x80\xff", sizeof(buf)) == 0);
    CHECK(dvm_get_le32(buf + 1) == UINT32_C(0x80345600));
    dvm_put_le24(buf + 1, 0x807d7e);
    CHECK(dvm_get_le24(buf + 1) == 0x807d7e && buf[0] == 0xff && buf[5] == 0xff);
    CHECK(DVM_RESPONSE_HEADER_SIZE + DVM_CAL_SNAPSHOT_SIZE == DVM_RESPONSE_MAX);
    CHECK(DVM_COMMAND_MAX == 27u);
    CHECK(DVM_COMMAND_HEADER_SIZE + DVM_SHELL_INPUT_MAX == DVM_COMMAND_MAX);
    CHECK(DVM_RESPONSE_HEADER_SIZE + DVM_CONFIG_SIZE == DVM_RESPONSE_MAX);
    CHECK(DVM_DATA_HEADER_SIZE + DVM_RECORD_SIZE * DVM_BATCH_RECORDS == 324u);
}

static void data_layout(void)
{
    const uint8_t* record = data + DVM_DATA_HEADER_SIZE;

    CHECK(data[0] == (DVM_TYPE_DATA | DVM_DATA_GAP));
    CHECK(data[1] == event[1]);
    CHECK(dvm_get_le16(data + 2) == 0xfffe);
    CHECK(sizeof(data) == DVM_DATA_HEADER_SIZE + 2u * DVM_RECORD_SIZE);
    CHECK(record[0] == 1 && dvm_get_le32(record + 1) == UINT32_C(0xff7d7e));
    record += DVM_RECORD_SIZE;
    CHECK(record[0] == 0 && dvm_get_le32(record + 1) == UINT32_C(0x800001));
    CHECK(command[0] == (DVM_TYPE_COMMAND | DVM_CMD_GET));
    CHECK(response[0] == (DVM_TYPE_RESPONSE | DVM_RESULT_OK));
    CHECK(event[0] == (DVM_TYPE_EVENT | DVM_EVENT_STATE_CHANGED));
    CHECK(sizeof(event) == 1u + DVM_CONFIG_SIZE);
    CHECK(event[2] == (DVM_CONFIG_CH0 | DVM_CONFIG_CH1 | DVM_CONFIG_RUN | DVM_CONFIG_AGC0));
    CHECK(dvm_get_le32(event + 7) == UINT32_C(12500000));
    CHECK(dvm_get_le32(event + 11) == UINT32_C(80000));
    uint8_t voltage[DVM_DATA_HEADER_SIZE + DVM_RECORD_SIZE] = {
        DVM_TYPE_DATA | DVM_DATA_VOLTAGE, 7, 0, 0, DVM_CH0
    };
    dvm_put_le32(voltage + DVM_DATA_HEADER_SIZE + 1, (uint32_t)-67108864);
    CHECK((voltage[0] & DVM_DATA_VOLTAGE) != 0);
    CHECK((int32_t)dvm_get_le32(voltage + DVM_DATA_HEADER_SIZE + 1) == -67108864);
}

static void stream(void)
{
    for (size_t split = 0; split <= sizeof(data); split++) {
        uint16_t fcs = dvm_wire_fcs16_update(DVM_FCS_INIT, data, split);
        fcs = dvm_wire_fcs16_update(fcs, NULL, 0);
        fcs = dvm_wire_fcs16_update(fcs, data + split, sizeof(data) - split);
        CHECK((fcs ^ DVM_FCS_XOR) == 0xe812);
    }
}

int main(int argc, char* argv[])
{
    CHECK(argc == 2);
    if (strcmp(argv[1], "golden") == 0) {
        golden();
    } else if (strcmp(argv[1], "bounds") == 0) {
        bounds();
    } else if (strcmp(argv[1], "data") == 0) {
        data_layout();
    } else if (strcmp(argv[1], "stream") == 0) {
        stream();
    } else {
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}
