#include "self_store.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include "rate.h"
#include "store_io.h"

#define SELF_HEADER 12u
#define SELF_VERSION 3u /* Offset of the version byte. */
#define SELF_CHANNEL 4u
#define SELF_RESERVED 5u
#define SELF_LENGTH 6u
#define SELF_SEQUENCE 8u
#define SELF_LEGACY_VERSION 1u
#define SELF_BANK_VERSION 2u
#define SELF_ENTRY 88u
#define SELF_COUNT 10u
#define SELF_FCS_SIZE 2u
#define SELF_SIZE (SELF_HEADER + SELF_ENTRY + SELF_FCS_SIZE)
#define SELF_BANK (SELF_HEADER + SELF_COUNT * SELF_ENTRY + SELF_FCS_SIZE)
#define SELF_LEGACY_INDEX (-1)

static const char* const g_self_slots[2][2] = {
    { DVM_STORE_DIR "/dvm-self0.0", DVM_STORE_DIR "/dvm-self0.1" },
    { DVM_STORE_DIR "/dvm-self1.0", DVM_STORE_DIR "/dvm-self1.1" },
};

static const char* const g_self_banks[2][3] = {
    { DVM_STORE_DIR "/dvm-selfbank0.0", DVM_STORE_DIR "/dvm-selfbank0.1",
        DVM_STORE_DIR "/dvm-selfbank0.tmp" },
    { DVM_STORE_DIR "/dvm-selfbank1.0", DVM_STORE_DIR "/dvm-selfbank1.1",
        DVM_STORE_DIR "/dvm-selfbank1.tmp" },
};

_Static_assert(sizeof(g_dvm_cal_store_scratch.bytes) >= SELF_ENTRY,
    "shared scratch must fit one self entry");
_Static_assert(sizeof(struct dvm_self_table) == SELF_ENTRY, "self entry size");

struct self_source {
    const char* path;
    uint32_t sequence;
    int slot;
    bool bank;
};

static int self_index(uint32_t rate)
{
    uint32_t request;
    uint32_t actual;
    for (uint8_t i = 0; i < dvm_rate_count(); i++) {
        if (dvm_rate_get(i, &request, &actual) == 0 && actual == rate) {
            return i;
        }
    }

    return -EINVAL;
}

/* Convert the scratch entry in place; its aligned native view is used only
 * after decoding. Read each field before overwriting its own bytes.
 */
static void self_decode(void)
{
    uint8_t* p = g_dvm_cal_store_scratch.bytes;
    struct dvm_self_table* table = &g_dvm_cal_store_scratch.table;
    table->rate_mhz = dvm_get_le32(p);
    table->fingerprint = dvm_get_le32(p + 4);
    for (unsigned int i = 0; i < DVM_SELF_POINTS; i++) {
        table->point[i].high = dvm_get_le32(p + 8 + i * 8);
        table->point[i].low = dvm_get_le32(p + 12 + i * 8);
    }
}

static void self_encode(const struct dvm_self_table* table)
{
    uint8_t* p = g_dvm_cal_store_scratch.bytes;
    dvm_put_le32(p, table->rate_mhz);
    dvm_put_le32(p + 4, table->fingerprint);
    for (unsigned int i = 0; i < DVM_SELF_POINTS; i++) {
        dvm_put_le32(p + 8 + i * 8, table->point[i].high);
        dvm_put_le32(p + 12 + i * 8, table->point[i].low);
    }
}

static int self_entry(int index)
{
    self_decode();
    const struct dvm_self_table* table = &g_dvm_cal_store_scratch.table;
    if (!dvm_self_table_valid(table))
        return -EBADMSG;
    if (index >= 0 && table->rate_mhz != 0) {
        uint32_t request, actual;
        if (dvm_rate_get(index, &request, &actual) < 0 || actual != table->rate_mhz)
            return -EBADMSG;
    }
    return 0;
}

/* Validate the entire bank, including unrelated rates and empty entries.
 * A corrupt/unsupported stale slot also fails closed, never falls back.
 */
static int self_read(const char* path, uint8_t channel, bool bank,
    uint32_t* sequence)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return -errno;
    }

    uint8_t* p = g_dvm_cal_store_scratch.bytes;
    int ret = dvm_store_read(fd, p, SELF_HEADER);
    if (ret < 0) {
        return dvm_store_close(fd, ret);
    }

    uint8_t version = bank ? SELF_BANK_VERSION : SELF_LEGACY_VERSION;
    unsigned int size = bank ? SELF_BANK : SELF_SIZE;
    if (memcmp(p, "DVS", SELF_VERSION) != 0 || p[SELF_VERSION] != version
        || p[SELF_CHANNEL] != channel || p[SELF_RESERVED] != 0
        || dvm_get_le16(p + SELF_LENGTH) != size) {
        return dvm_store_close(fd, -EBADMSG);
    }

    uint32_t seq = dvm_get_le32(p + SELF_SEQUENCE);
    uint16_t crc = dvm_wire_fcs16_update(DVM_FCS_INIT, p, SELF_HEADER);
    unsigned int count = bank ? SELF_COUNT : 1;
    for (unsigned int i = 0; ret == 0 && i < count; i++) {
        ret = dvm_store_read(fd, p, SELF_ENTRY);
        if (ret == 0) {
            crc = dvm_wire_fcs16_update(crc, p, SELF_ENTRY);
            ret = self_entry(bank ? (int)i : SELF_LEGACY_INDEX);
        }
    }

    if (ret == 0) {
        ret = dvm_store_read(fd, p, SELF_FCS_SIZE);
        if (ret == 0 && dvm_get_le16(p) != (uint16_t)(crc ^ DVM_FCS_XOR)) {
            ret = -EBADMSG;
        }
    }

    if (ret == 0)
        ret = dvm_store_eof(fd);
    ret = dvm_store_close(fd, ret);
    if (ret == 0) {
        *sequence = seq;
    }

    return ret;
}

static int self_pick(uint8_t channel, struct self_source* source)
{
    const char* const* paths = source->bank ? g_self_banks[channel] : g_self_slots[channel];
    uint32_t first_seq = 0;
    uint32_t second_seq = 0;
    int first = self_read(paths[0], channel, source->bank, &first_seq);
    if (first < 0 && first != -ENOENT) {
        return first;
    }

    int second = self_read(paths[1], channel, source->bank, &second_seq);
    int slot = dvm_store_latest(first, first_seq, second, second_seq);
    if (slot < 0)
        return slot;
    source->slot = slot;
    source->path = slot == DVM_STORE_EMPTY ? NULL : paths[slot];
    source->sequence = source->slot == 1 ? second_seq : first_seq;
    return 0;
}

static int self_latest(uint8_t channel, struct self_source* source)
{
    if (dvm_rate_count() != SELF_COUNT)
        return -EINVAL;
    int ret = dvm_store_mount();
    source->bank = true;
    if (ret == 0) {
        ret = self_pick(channel, source);
    }

    /* Once either bank exists, legacy is never consulted, even when all
     * entries are cleared. Old files are retained, not unlinked for space.
     */
    if (ret == 0 && source->path == NULL) {
        source->bank = false;
        ret = self_pick(channel, source);
    }

    return ret;
}

static int self_fetch(const struct self_source* source, int index)
{
    struct dvm_self_table* table = &g_dvm_cal_store_scratch.table;
    memset(table, 0, sizeof(*table));
    if (source->path == NULL) {
        return 0;
    }

    int fd = open(source->path, O_RDONLY);
    if (fd < 0) {
        return errno == ENOENT ? -EIO : -errno;
    }

    off_t offset = SELF_HEADER + (source->bank ? index * SELF_ENTRY : 0);
    int ret = -EIO;
    if (lseek(fd, offset, SEEK_SET) == offset)
        ret = dvm_store_read(fd, g_dvm_cal_store_scratch.bytes, SELF_ENTRY);
    ret = dvm_store_close(fd, ret);
    if (ret == 0) {
        ret = self_entry(source->bank ? index : SELF_LEGACY_INDEX);
        if (!source->bank && self_index(table->rate_mhz) != index) {
            memset(table, 0, sizeof(*table));
        }
    }

    return ret;
}

static int self_change(const struct dvm_self_table* table, uint8_t channel,
    uint32_t rate)
{
    struct self_source source;
    int ret = self_latest(channel, &source);
    if (ret < 0) {
        return ret;
    }

    uint32_t sequence = source.bank ? source.sequence + 1 : 0;
    unsigned int target = source.bank ? source.slot ^ 1 : 0;
    const char* temp = g_self_banks[channel][2];
    uint8_t* p = g_dvm_cal_store_scratch.bytes;
    memset(p, 0, SELF_HEADER);
    memcpy(p, "DVS", SELF_VERSION);
    p[SELF_VERSION] = SELF_BANK_VERSION;
    p[SELF_CHANNEL] = channel;
    dvm_put_le16(p + SELF_LENGTH, SELF_BANK);
    dvm_put_le32(p + SELF_SEQUENCE, sequence);
    uint16_t crc = dvm_wire_fcs16_update(DVM_FCS_INIT, p, SELF_HEADER);
    ret = dvm_store_stage(temp, SELF_HEADER, true);
    int index = rate != 0 ? self_index(rate) : SELF_LEGACY_INDEX;
    for (int i = 0; ret == 0 && i < (int)SELF_COUNT; i++) {
        if (rate == 0 || i == index) {
            memset(p, 0, SELF_ENTRY);
            if (table != NULL) {
                self_encode(table);
            }
        } else {
            ret = self_fetch(&source, i);
            if (ret < 0) {
                break;
            }

            /* Re-encode in place. The source file is closed before append. */
            self_encode(&g_dvm_cal_store_scratch.table);
        }

        crc = dvm_wire_fcs16_update(crc, p, SELF_ENTRY);
        ret = dvm_store_stage(temp, SELF_ENTRY, false);
    }

    if (ret == 0) {
        dvm_put_le16(p, crc ^ DVM_FCS_XOR);
        ret = dvm_store_stage(temp, SELF_FCS_SIZE, false);
    }

    if (ret == 0) {
        uint32_t checked;
        ret = self_read(temp, channel, true, &checked);
        if (ret == 0 && checked != sequence) {
            ret = -EBADMSG;
        }
    }

    if (ret < 0) {
        return ret;
    }

    return dvm_store_publish(temp, g_self_banks[channel][target]);
}

int dvm_self_store_load(struct dvm_self_table* table, uint8_t channel,
    uint32_t actual_mhz)
{
    if (table == NULL || channel >= 2) {
        return -EINVAL;
    }

    int index = self_index(actual_mhz);
    if (index < 0) {
        memset(table, 0, sizeof(*table));
        return 0;
    }

    struct self_source source;
    int ret = self_latest(channel, &source);
    if (ret == 0) {
        ret = self_fetch(&source, index);
    }

    if (ret == 0) {
        memcpy(table, &g_dvm_cal_store_scratch.table, sizeof(*table));
    }

    return ret;
}

int dvm_self_store_save(const struct dvm_self_table* table, uint8_t channel)
{
    if (channel >= 2 || !dvm_self_table_valid(table) || self_index(table->rate_mhz) < 0) {
        return -EINVAL;
    }

    return self_change(table, channel, table->rate_mhz);
}

int dvm_self_store_clear(uint8_t channel, uint32_t actual_mhz)
{
    if (channel >= 2 || (actual_mhz != 0 && self_index(actual_mhz) < 0)) {
        return -EINVAL;
    }

    return self_change(NULL, channel, actual_mhz);
}
