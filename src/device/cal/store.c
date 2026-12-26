#include "store.h"

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <string.h>

#include "dvm_wire.h"
#include "store_io.h"

#define CAL_SEQ 4
#define CAL_CHANNEL 8
#define CAL_VALID 9
#define CAL_ZERO 10
#define CAL_CODES 11
#define CAL_GAINS 3u
#define CAL_TABLE_BYTES (CAL_GAINS * 4u)
#define CAL_REFS (CAL_CODES + 4u * CAL_TABLE_BYTES)
#define CAL_POINTS (CAL_REFS + CAL_TABLE_BYTES)
#define CAL_CRC (CAL_POINTS + DVM_CAL_MAX_POINTS * sizeof(struct dvm_cal_point))
#define CAL_SIZE (CAL_CRC + 2)
#define CAL_MASK 0x07u
#define CAL_CODE_MAX 0xffffffu

struct cal_files {
    const char* slot[2];
    const char* temp;
};

static const struct cal_files g_cal_files[] = {
    { { DVM_STORE_DIR "/dvm-ext0.0", DVM_STORE_DIR "/dvm-ext0.1" }, DVM_STORE_DIR "/dvm-ext0.tmp" },
    { { DVM_STORE_DIR "/dvm-ext1.0", DVM_STORE_DIR "/dvm-ext1.1" }, DVM_STORE_DIR "/dvm-ext1.tmp" },
};
static const uint8_t g_cal_magic[] = { 'D', 'V', 'C', 6 };

_Static_assert(sizeof(struct dvm_cal_point) == 8, "calibration point size");
_Static_assert(sizeof(g_dvm_cal_store_scratch.bytes) == CAL_SIZE,
    "shared scratch must fit one external record");

static bool cal_code_valid(uint32_t code, bool present)
{
    return present ? code > 0 && code < CAL_CODE_MAX : code == 0;
}

static bool cal_point_inside(uint32_t code, uint32_t uv, uint32_t zero,
    uint32_t reference, uint32_t reference_uv)
{
    return zero > 0 && reference < CAL_CODE_MAX && code > zero && code < reference
        && uv > 0 && uv < reference_uv;
}

static bool cal_points_ordered(uint32_t code, uint32_t uv,
    uint32_t other_code, uint32_t other_uv)
{
    return (code < other_code && uv < other_uv) || (code > other_code && uv > other_uv);
}

int dvm_cal_store_point(struct dvm_cal_store* store,
    uint8_t gain, uint32_t code, uint32_t uv)
{
    int empty = -1;
    int replace = -1;
    uint32_t nearest_uv = UINT32_MAX;

    if (store == NULL || gain >= CAL_GAINS
        || !(store->valid_gains & (1u << gain))) {
        return -EINVAL;
    }

    uint32_t zero = store->zero_code[gain];
    uint32_t reference = store->reference_code[gain];
    uint32_t reference_uv = store->reference_uv[gain];
    if (!dvm_cal_reference_matches_gain(reference_uv, gain) || zero == 0
        || reference >= CAL_CODE_MAX || reference <= zero
        || !cal_code_valid(store->az_code[gain], true)) {
        return -EINVAL;
    }

    if (!cal_point_inside(code, uv, zero, reference, reference_uv)) {
        return -ERANGE;
    }

    /* Point identity depends only on the actual voltage within 1% of the
     * nominal range, not on ADC code drift or sample noise. Keep the exact
     * supplied uV when replacing; equal distances retain the lowest slot.
     */

    uint32_t merge_uv = dvm_cal_nominal_uv(gain) / 100;
    struct dvm_cal_point* points = store->points;

    for (unsigned int i = 0; i < DVM_CAL_MAX_POINTS; i++) {
        const struct dvm_cal_point* point = &points[i];
        uint32_t other_uv = dvm_get_le32(point->uv);
        if (other_uv == 0) {
            if (empty < 0) {
                empty = i;
            }

            continue;
        }

        if (point->gain == gain) {
            uint32_t uv_distance = uv > other_uv ? uv - other_uv : other_uv - uv;
            if (uv_distance <= merge_uv && (replace < 0 || uv_distance < nearest_uv)) {
                nearest_uv = uv_distance;
                replace = i;
            }
        }
    }

    for (unsigned int i = 0; i < DVM_CAL_MAX_POINTS; i++) {
        const struct dvm_cal_point* point = &points[i];
        uint32_t other_uv = dvm_get_le32(point->uv);
        if ((int)i != replace && other_uv != 0 && point->gain == gain
            && !cal_points_ordered(code, uv, dvm_get_le24(point->code), other_uv)) {
            return -EINVAL;
        }
    }

    int slot = replace >= 0 ? replace : empty;
    if (slot < 0) {
        return -ENOSPC;
    }

    dvm_put_le24(points[slot].code, code);
    dvm_put_le32(points[slot].uv, uv);
    points[slot].gain = gain;
    return slot;
}

int dvm_cal_store_delete(struct dvm_cal_store* store,
    uint8_t gain, uint8_t index)
{
    if (store == NULL || gain >= 3 || index >= DVM_CAL_MAX_POINTS) {
        return -EINVAL;
    }

    struct dvm_cal_point* point = &store->points[index];
    if (dvm_get_le32(point->uv) == 0) {
        return -ENOENT;
    }

    if (point->gain != gain) {
        return -EINVAL;
    }

    memset(point, 0, sizeof(*point));
    return 0;
}

void dvm_cal_store_clear(struct dvm_cal_store* store,
    uint8_t gain, bool inl_only)
{
    if (store == NULL || (gain >= 3 && gain != UINT8_MAX)) {
        return;
    }

    for (unsigned int i = 0; i < DVM_CAL_MAX_POINTS; i++) {
        struct dvm_cal_point* point = &store->points[i];
        if (gain == UINT8_MAX || point->gain == gain) {
            memset(point, 0, sizeof(*point));
        }
    }

    if (inl_only) {
        return;
    }

    store->zero_ready = false;
    memset(store->pending_zero_code, 0,
        sizeof(store->pending_zero_code));
    for (unsigned int g = 0; g < 3; g++) {
        if (gain == UINT8_MAX || g == gain) {
            store->valid_gains &= ~(1u << g);
            store->zero_code[g] = 0;
            store->reference_code[g] = 0;
            store->az_code[g] = 0;
            store->reference_uv[g] = 0;
        }
    }
}

static int cal_validate_record(const uint8_t* record)
{
    uint8_t mask = record[CAL_VALID];
    uint8_t zero_ready = record[CAL_ZERO];
    if ((mask & ~CAL_MASK) != 0 || zero_ready > 1) {
        return -EBADMSG;
    }

    for (uint8_t gain = 0; gain < CAL_GAINS; gain++) {
        bool valid = (mask & (1u << gain)) != 0;
        size_t offset = gain * 4u;
        const uint8_t* p = record + CAL_CODES + offset;
        uint32_t pending = dvm_get_le32(p);
        uint32_t zero = dvm_get_le32(p + CAL_TABLE_BYTES);
        uint32_t reference = dvm_get_le32(p + 2 * CAL_TABLE_BYTES);
        uint32_t az = dvm_get_le32(p + 3 * CAL_TABLE_BYTES);
        uint32_t uv = dvm_get_le32(record + CAL_REFS + offset);
        if ((valid ? !dvm_cal_reference_matches_gain(uv, gain) : uv != 0)
            || !cal_code_valid(pending, zero_ready) || !cal_code_valid(zero, valid)
            || !cal_code_valid(reference, valid) || !cal_code_valid(az, valid)
            || (valid && reference <= zero)) {
            return -EBADMSG;
        }
    }

    for (unsigned int i = 0; i < DVM_CAL_MAX_POINTS; i++) {
        struct dvm_cal_point point;
        memcpy(&point, record + CAL_POINTS + i * sizeof(point), sizeof(point));
        uint32_t uv = dvm_get_le32(point.uv);
        if (uv == 0) {
            continue;
        }

        uint8_t gain = point.gain;
        if (gain >= CAL_GAINS || !(mask & (1u << gain))) {
            return -EBADMSG;
        }

        size_t offset = gain * 4u;
        const uint8_t* p = record + CAL_CODES + offset;
        uint32_t code = dvm_get_le24(point.code);
        if (!cal_point_inside(code, uv, dvm_get_le32(p + CAL_TABLE_BYTES),
                dvm_get_le32(p + 2 * CAL_TABLE_BYTES),
                dvm_get_le32(record + CAL_REFS + offset))) {
            return -EBADMSG;
        }

        for (unsigned int j = 0; j < i; j++) {
            struct dvm_cal_point other;
            memcpy(&other, record + CAL_POINTS + j * sizeof(other), sizeof(other));
            uint32_t other_uv = dvm_get_le32(other.uv);
            if (other_uv != 0 && other.gain == gain
                && !cal_points_ordered(code, uv, dvm_get_le24(other.code), other_uv)) {
                return -EBADMSG;
            }
        }
    }

    return 0;
}

static int cal_read_slot(const char* path, uint8_t channel, uint8_t* record)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -errno;
    int ret = dvm_store_read(fd, record, CAL_SIZE);
    if (ret == 0)
        ret = dvm_store_eof(fd);
    ret = dvm_store_close(fd, ret);
    if (ret < 0)
        return ret;
    if (memcmp(record, g_cal_magic, sizeof(g_cal_magic)) != 0
        || record[CAL_CHANNEL] != channel
        || dvm_get_le16(record + CAL_CRC) != dvm_wire_fcs16(record, CAL_CRC)) {
        return -EBADMSG;
    }
    return cal_validate_record(record);
}

static int cal_latest(uint8_t channel, uint8_t* record)
{
    int ret = dvm_store_mount();
    if (ret < 0)
        return ret;

    const char* const* slots = g_cal_files[channel].slot;
    int first = cal_read_slot(slots[0], channel, record);
    if (first < 0 && first != -ENOENT)
        return first;
    uint32_t seq0 = first == 0 ? dvm_get_le32(record + CAL_SEQ) : 0;
    int second = cal_read_slot(slots[1], channel, record);
    uint32_t seq1 = second == 0 ? dvm_get_le32(record + CAL_SEQ) : 0;
    int slot = dvm_store_latest(first, seq0, second, seq1);
    if (slot != 0)
        return slot;

    /* Both reads share the same scratch. Reload slot 0 and check it
     * still names the generation selected above.
     */
    ret = cal_read_slot(slots[0], channel, record);
    if (ret < 0)
        return ret == -ENOENT ? -EIO : ret;
    return dvm_get_le32(record + CAL_SEQ) == seq0 ? 0 : -EBADMSG;
}

static int cal_verify(const char* path, const uint8_t* record)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -errno;

    /* Compare the complete staged record without a second table buffer. */
    uint8_t check[32];
    int ret = 0;
    for (size_t offset = 0; offset < CAL_SIZE; offset += sizeof(check)) {
        size_t count = CAL_SIZE - offset;
        if (count > sizeof(check))
            count = sizeof(check);
        ret = dvm_store_read(fd, check, count);
        if (ret < 0)
            break;
        if (memcmp(record + offset, check, count) != 0) {
            ret = -EIO;
            break;
        }
    }
    if (ret == 0)
        ret = dvm_store_eof(fd);
    return dvm_store_close(fd, ret);
}

int dvm_cal_store_load(struct dvm_cal_store* store, uint8_t channel)
{
    if (store == NULL || channel >= sizeof(g_cal_files) / sizeof(g_cal_files[0])) {
        return -EINVAL;
    }

    uint8_t* record = g_dvm_cal_store_scratch.bytes;
    int slot = cal_latest(channel, record);
    if (slot < 0) {
        return slot;
    }
    if (slot == DVM_STORE_EMPTY) {
        memset(store, 0, sizeof(*store));
        return 0;
    }

    store->valid_gains = record[CAL_VALID];
    store->zero_ready = record[CAL_ZERO];
    uint32_t* const tables[] = {
        store->pending_zero_code, store->zero_code, store->reference_code,
        store->az_code, store->reference_uv
    };
    const uint8_t* p = record + CAL_CODES;
    for (unsigned int t = 0; t < sizeof(tables) / sizeof(tables[0]); t++) {
        for (unsigned int g = 0; g < CAL_GAINS; g++, p += 4) {
            tables[t][g] = dvm_get_le32(p);
        }
    }
    memcpy(store->points, record + CAL_POINTS, sizeof(store->points));
    return 0;
}

int dvm_cal_store_save(const struct dvm_cal_store* store, uint8_t channel)
{
    if (store == NULL || channel >= sizeof(g_cal_files) / sizeof(g_cal_files[0])) {
        return -EINVAL;
    }

    uint8_t* record = g_dvm_cal_store_scratch.bytes;
    const struct cal_files* files = &g_cal_files[channel];
    int slot = cal_latest(channel, record);
    if (slot < 0) {
        return slot;
    }

    uint32_t seq = slot == DVM_STORE_EMPTY ? 0 : dvm_get_le32(record + CAL_SEQ) + 1;
    const char* target = files->slot[slot == 0 ? 1 : 0];
    memcpy(record, g_cal_magic, sizeof(g_cal_magic));
    dvm_put_le32(record + CAL_SEQ, seq);
    record[CAL_CHANNEL] = channel;
    record[CAL_VALID] = store->valid_gains;
    record[CAL_ZERO] = store->zero_ready;
    const uint32_t* const tables[] = {
        store->pending_zero_code, store->zero_code, store->reference_code,
        store->az_code, store->reference_uv
    };
    uint8_t* p = record + CAL_CODES;
    for (unsigned int t = 0; t < sizeof(tables) / sizeof(tables[0]); t++) {
        for (unsigned int g = 0; g < CAL_GAINS; g++, p += 4) {
            dvm_put_le32(p, tables[t][g]);
        }
    }
    memcpy(record + CAL_POINTS, store->points, sizeof(store->points));
    if (cal_validate_record(record) < 0) {
        return -EINVAL;
    }

    dvm_put_le16(record + CAL_CRC, dvm_wire_fcs16(record, CAL_CRC));
    int ret = dvm_store_stage(files->temp, CAL_SIZE, true);
    if (ret == 0)
        ret = cal_verify(files->temp, record);
    if (ret < 0)
        return ret;
    return dvm_store_publish(files->temp, target);
}
