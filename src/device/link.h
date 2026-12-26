#ifndef DVM_LINK_H
#define DVM_LINK_H

#include <nuttx/config.h>
#include <poll.h>

#include "acquisition.h"
#ifdef CONFIG_NSH_LIBRARY
#include "shell.h"
#endif
#include "transport.h"

/* Owned by one service loop. The service fills reply/immediate, may read
 * paused, and carries acquisition gaps (including non-DATA items) in gap.
 * Use pause() to change the pause state. Other fields are module-owned.
 */
struct dvm_link {
    struct dvm_transport transport;
#ifdef CONFIG_NSH_LIBRARY
    struct dvm_shell shell;
#endif
    struct dvm_acquisition_span data;
    uint8_t reply[DVM_RESPONSE_MAX];
    uint8_t immediate[DVM_RESPONSE_HEADER_SIZE];
    uint8_t reply_len;
    uint8_t generation;
    bool voltage;
    bool paused;
    bool gap;
    bool opened;
    uint8_t tx_owner;
};

int dvm_link_open(struct dvm_link* l);
/* Safe on a zero-initialized link, after a failed open, or after close.
 * Cancels TX before returning any loan.
 */
void dvm_link_close(struct dvm_link* l);

/* Prepare poll slots and return the effective timeout; does not poll. */
int dvm_link_poll(struct dvm_link* l, struct pollfd* uart, struct pollfd* shell, int max_ms);
/* After a successful poll (including timeout). A timeout can still service
 * buffered UART bytes; do not call on EINTR. Returns a body length, zero,
 * or negative errno. Rechecks reply eligibility after other inputs run.
 */
int dvm_link_receive(struct dvm_link* l, short uart_events, short shell_events,
    uint8_t command[DVM_COMMAND_MAX]);
int dvm_link_transmit(struct dvm_link* l, short uart_events);

/* idle() is a frame boundary, not a test for queued control replies. */
bool dvm_link_idle(const struct dvm_link* l);
bool dvm_link_borrowed(const struct dvm_link* l);
bool dvm_link_enabled(const struct dvm_link* l);
void dvm_link_pause(struct dvm_link* l, bool paused);
/* Common mapping for synchronous command admission and Shell responses. */
uint8_t dvm_link_result(int ret);
/* Only classified Shell commands; an error is also encoded in immediate. */
int dvm_link_shell(struct dvm_link* l, const uint8_t* command, uint8_t len);
/* Offer one prepared span while enabled and not borrowed. Keep records
 * stable until borrowed() becomes false. Only the span descriptor is copied.
 */
void dvm_link_data(struct dvm_link* l, const struct dvm_acquisition_span* span,
    uint8_t generation, bool voltage);

#endif /* DVM_LINK_H */
