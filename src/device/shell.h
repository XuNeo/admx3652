#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "dvm_wire.h"

/* Only the DVM loop uses this state. A zero-initialized session is closed. */
struct dvm_shell {
    pid_t pid;
    int input;
    int output;
    uint8_t data[DVM_SHELL_DATA_MAX];
    uint8_t last[DVM_COMMAND_MAX];
    uint8_t last_len;
    uint8_t len; /* UINT8_MAX is the pending SHELL_CLOSED event. */
    bool in_flight;
    bool gap;
};

/* Command body is already classified by the dispatcher. */
int dvm_shell_command(struct dvm_shell* shell, const uint8_t* body, uint8_t len);
void dvm_shell_close(struct dvm_shell* shell);

bool dvm_shell_active(const struct dvm_shell* shell);
bool dvm_shell_pending(const struct dvm_shell* shell);
bool dvm_shell_closing(const struct dvm_shell* shell);
int dvm_shell_pollfd(const struct dvm_shell* shell);
/* Read once if pollable. Returns bytes read, or zero (including EOF/error,
 * which queue SHELL_CLOSED rather than failing the service).
 */
int dvm_shell_receive(struct dvm_shell* shell);

/* Peek the pending event's one-byte header and optional body. */
bool dvm_shell_output(const struct dvm_shell* shell, uint8_t* header,
    const void** data, size_t* len);
/* After transport accepts output: true borrows the body; false consumes
 * the event and releases its body. Complete a borrowed event with false.
 */
void dvm_shell_tx(struct dvm_shell* shell, bool busy);
bool dvm_shell_take_gap(struct dvm_shell* shell);
