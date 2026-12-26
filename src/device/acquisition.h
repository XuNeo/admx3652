#ifndef DVM_ACQUISITION_H
#define DVM_ACQUISITION_H

#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include <nuttx/analog/adc.h>

#include "adc.h"
#include "dvm_wire.h"

struct dvm_config;

enum dvm_acquisition_state {
    DVM_ACQ_STOPPED,
    DVM_ACQ_SAMPLING,
    DVM_ACQ_DRAINING,
};

struct dvm_acquisition_batch {
    struct adc_msg_s records[DVM_BATCH_RECORDS];
    uint16_t dropped_after;
    uint8_t used;
    uint8_t sent;
    bool gap_after;
};

/* Caller-allocated, zero-initialized before first use. Calibration may
 * save/restore sequence across its captures; other fields are module-owned.
 */

struct dvm_acquisition {
    dvm_adc_t* adc;
    enum dvm_acquisition_state state;
    struct dvm_acquisition_batch batches[2];
    clock_t fill_started;
    uint16_t sequence;
    uint8_t head;
    uint8_t ready;
    uint8_t channel_mask;
    uint8_t expected;
    bool fifo_empty;
};

/* A contiguous valid span, an invalid singleton with raw channel/status
 * (which may be from a disabled or unknown channel),
 * or a gap-only event (records == NULL, count == 0). sequence identifies
 * the first record or, for a gap-only event, the next sequence after any
 * known drops. gap reports a discontinuity before or at this item; the SEND
 * consumer carries it through non-DATA items to the next DATA frame.
 */

struct dvm_acquisition_span {
    struct adc_msg_s* records;
    uint8_t count;
    uint16_t sequence;
    bool gap;
    bool invalid;
};

/* Lifecycle calls require the previous span to have been released. Configure
 * gates delivery without standby, then clears old batches. Start and resume
 * clear the hardware FIFO before accepting a new generation. Stop retains all
 * tail records until receive/next drain them; reset acknowledges that boundary.
 */
int dvm_acquisition_open(struct dvm_acquisition* m);
int dvm_acquisition_close(struct dvm_acquisition* m);
int dvm_acquisition_configure(struct dvm_acquisition* m, struct dvm_config* cfg,
    const struct dvm_config* previous);
int dvm_acquisition_start(struct dvm_acquisition* m, uint8_t channel_mask,
    dvm_adc_early_cb_t callback);
int dvm_acquisition_stop(struct dvm_acquisition* m);
int dvm_acquisition_resume(struct dvm_acquisition* m, uint8_t channel_mask);
void dvm_acquisition_reset(struct dvm_acquisition* m, uint8_t channel_mask);

/* Prepare the ADC fd and next batch/drain deadline. A borrowed span prevents
 * reuse, not ADC reads: live overflow is still counted. Stopped tails are
 * software-ready and never discarded. Call receive only after a successful
 * poll (including timeout), never after EINTR or another poll error.
 */
int dvm_acquisition_poll(struct dvm_acquisition* m, struct pollfd* fd,
    bool borrowed, int timeout_ms);
int dvm_acquisition_receive(struct dvm_acquisition* m, short revents);
bool dvm_acquisition_drained(const struct dvm_acquisition* m);

/* The span borrows mutable FIFO records until the next call to next() or
 * reset(), even if next() returns false. Call only when SEND no longer
 * holds the previous span, or after CAL consumed it synchronously.
 */

bool dvm_acquisition_next(struct dvm_acquisition* m, struct dvm_acquisition_span* span);

#endif /* DVM_ACQUISITION_H */
