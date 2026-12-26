#ifndef DVM_TRANSPORT_H
#define DVM_TRANSPORT_H

#include <stdbool.h>

#include "dvm_wire.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DVM_TX_CHUNK_SIZE 128u
#define DVM_RX_CHUNK_SIZE 32u
#define DVM_RX_FRAME_MAX (DVM_COMMAND_MAX + DVM_FCS_SIZE)

/* Caller-allocated state; fields are private. All calls use the same loop. */

struct dvm_transport {
    int fd;
    uint8_t tx_chunk[DVM_TX_CHUNK_SIZE];
    uint8_t tx_pos;
    uint8_t tx_len;
    const uint8_t* tx_data;
    uint16_t tx_data_len;
    uint16_t tx_offset;
    uint8_t tx_head_len; /* Nonzero while a frame is pending. */
    uint8_t tx_head[DVM_RESPONSE_MAX];
    uint8_t tx_fcs[DVM_FCS_SIZE];
    uint8_t rx_pos;
    uint8_t rx_len;
    uint8_t rx_used;
    bool rx_escape;
    bool rx_discard;
    uint8_t rx_chunk[DVM_RX_CHUNK_SIZE];
    uint8_t rx_frame[DVM_RX_FRAME_MAX];
};

int dvm_transport_open(struct dvm_transport* t);
void dvm_transport_close(struct dvm_transport* t);
int dvm_transport_fd(const struct dvm_transport* t);

/* Call receive on POLLIN or when rx_buffered. Returns a CRC-valid body
 * without FCS, 0 (out unchanged), or negative errno on a fatal error.
 * The service handles message types, direction and body layout.
 */

bool dvm_transport_rx_buffered(const struct dvm_transport* t);
int dvm_transport_receive(struct dvm_transport* t,
    uint8_t out[DVM_COMMAND_MAX]);

/* Send queues one frame; it copies head and borrows DATA or shell output.
 * Do not change or reuse data until tx_busy is false or after close.
 * Advance on POLLOUT; a short write or EAGAIN is normal. A successful
 * frame tail write releases data, without waiting for physical TX drain.
 * A negative result from advance is fatal; close instead of retrying.
 */

bool dvm_transport_tx_busy(const struct dvm_transport* t);

int dvm_transport_send(struct dvm_transport* t, const void* head,
    size_t head_len, const void* data, size_t data_len);
int dvm_transport_advance(struct dvm_transport* t);

#ifdef __cplusplus
}
#endif

#endif /* DVM_TRANSPORT_H */
