#include "link.h"

#include <errno.h>
#include <string.h>

#define LINK_POLL_ERRORS (POLLERR | POLLHUP | POLLNVAL)

enum tx_owner { TX_NONE,
    TX_DATA,
    TX_SHELL };

int dvm_link_open(struct dvm_link* l)
{
    memset(l, 0, sizeof(*l));
    l->opened = true; /* Cleanup is valid even if transport open fails. */
    return dvm_transport_open(&l->transport);
}

void dvm_link_close(struct dvm_link* l)
{
    if (!l->opened)
        return;
    dvm_transport_close(&l->transport);
#ifdef CONFIG_NSH_LIBRARY
    dvm_shell_close(&l->shell);
    dvm_shell_tx(&l->shell, false);
#endif
    l->data.records = NULL;
    l->tx_owner = TX_NONE;
    l->reply_len = 0;
    l->immediate[0] = 0;
    l->opened = false;
}

bool dvm_link_idle(const struct dvm_link* l)
{
    return !dvm_transport_tx_busy(&l->transport) && !dvm_link_borrowed(l);
}

bool dvm_link_borrowed(const struct dvm_link* l)
{
    return l->data.records != NULL;
}

bool dvm_link_enabled(const struct dvm_link* l)
{
#ifdef CONFIG_NSH_LIBRARY
    if (dvm_shell_active(&l->shell))
        return false;
#endif
    return !l->paused;
}

static void drop_pending_data(struct dvm_link* l)
{
    if (dvm_link_borrowed(l) && l->tx_owner != TX_DATA) {
        l->data.records = NULL;
        l->gap = true;
    }
}

void dvm_link_pause(struct dvm_link* l, bool paused)
{
    l->paused = paused;
    if (paused)
        drop_pending_data(l);
}

static bool receive_enabled(const struct dvm_link* l)
{
#ifdef CONFIG_NSH_LIBRARY
    if (dvm_shell_closing(&l->shell))
        return false;
#endif
    return !l->reply_len && !l->immediate[0];
}

int dvm_link_poll(struct dvm_link* l, struct pollfd* uart, struct pollfd* shell, int max_ms)
{
    bool tx = dvm_transport_tx_busy(&l->transport);
    bool rx = receive_enabled(l);
    *uart = (struct pollfd) { .fd = dvm_transport_fd(&l->transport),
        .events = (rx ? POLLIN : 0) | (tx ? POLLOUT : 0) };
#ifdef CONFIG_NSH_LIBRARY
    *shell = (struct pollfd) { .fd = dvm_shell_pollfd(&l->shell), .events = POLLIN };
    if (!tx && dvm_shell_pending(&l->shell))
        return 0;
#else
    *shell = (struct pollfd) { .fd = -1 };
#endif
    if ((rx && dvm_transport_rx_buffered(&l->transport))
        || (!tx && (l->reply_len || l->immediate[0] || dvm_link_borrowed(l))))
        return 0;
    return max_ms;
}

int dvm_link_receive(struct dvm_link* l, short uart_events, short shell_events,
    uint8_t command[DVM_COMMAND_MAX])
{
    if (uart_events & LINK_POLL_ERRORS)
        return -EIO;

#ifdef CONFIG_NSH_LIBRARY
    /* Consume the polled pipe before an UART command can replace it.
     * EOF queues SHELL_CLOSED, which must finish before another command.
     */
    if (shell_events & (POLLIN | LINK_POLL_ERRORS))
        dvm_shell_receive(&l->shell);
    l->gap |= dvm_shell_take_gap(&l->shell);
#else
    (void)shell_events;
#endif
    if (receive_enabled(l)
        && ((uart_events & POLLIN) || dvm_transport_rx_buffered(&l->transport)))
        return dvm_transport_receive(&l->transport, command);
    return 0;
}

uint8_t dvm_link_result(int ret)
{
    switch (ret) {
    case 0:
        return DVM_RESULT_OK;
    case -EINVAL:
        return DVM_RESULT_INVALID;
    case -EBUSY:
    case -EAGAIN:
        return DVM_RESULT_BUSY;
    default:
        return DVM_RESULT_FAILED;
    }
}

int dvm_link_shell(struct dvm_link* l, const uint8_t* command, uint8_t len)
{
    if (len < DVM_COMMAND_HEADER_SIZE)
        return -EINVAL; /* No request ID to acknowledge. */
#ifdef CONFIG_NSH_LIBRARY
    int ret = dvm_shell_command(&l->shell, command, len);
    l->immediate[0] = DVM_TYPE_RESPONSE | dvm_link_result(ret);
    l->immediate[1] = command[1];
    l->gap |= dvm_shell_take_gap(&l->shell);
    if (!dvm_link_enabled(l))
        drop_pending_data(l);
    return ret;
#else
    l->immediate[0] = DVM_TYPE_RESPONSE | DVM_RESULT_INVALID;
    l->immediate[1] = command[1];
    return -EINVAL;
#endif
}

void dvm_link_data(struct dvm_link* l, const struct dvm_acquisition_span* span,
    uint8_t generation, bool voltage)
{
    l->data = *span;
    l->generation = generation;
    l->voltage = voltage;
}

int dvm_link_transmit(struct dvm_link* l, short uart_events)
{
    if (dvm_transport_tx_busy(&l->transport)) {
        if (!(uart_events & POLLOUT))
            return 0;
        int ret = dvm_transport_advance(&l->transport);
        if (ret < 0 || dvm_transport_tx_busy(&l->transport))
            return ret;
        if (l->tx_owner == TX_DATA)
            l->data.records = NULL;
#ifdef CONFIG_NSH_LIBRARY
        else if (l->tx_owner == TX_SHELL)
            dvm_shell_tx(&l->shell, false);
#endif
        l->tx_owner = TX_NONE;
        return 0; /* Give a waiting configuration command the frame boundary. */
    }

    const void* body = NULL;
    size_t size = 0;
    uint8_t header[DVM_DATA_HEADER_SIZE];
    const uint8_t* head = header;
    uint8_t* pending = NULL;
    enum tx_owner owner = TX_NONE;
    size_t head_size;
    if (l->reply_len) {
        head = l->reply;
        head_size = l->reply_len;
        pending = &l->reply_len;
    } else if (l->immediate[0]) {
        head = l->immediate;
        head_size = sizeof(l->immediate);
        pending = l->immediate;
#ifdef CONFIG_NSH_LIBRARY
    } else if (dvm_shell_output(&l->shell, header, &body, &size)) {
        owner = TX_SHELL;
        head_size = 1;
#endif
    } else if (dvm_link_borrowed(l)) {
        owner = TX_DATA;
        head_size = sizeof(header);
        header[0] = DVM_TYPE_DATA;
        if (l->voltage)
            header[0] |= DVM_DATA_VOLTAGE;
        if (l->gap)
            header[0] |= DVM_DATA_GAP;
        header[1] = l->generation;
        dvm_put_le16(header + 2, l->data.sequence);
        body = l->data.records;
        size = l->data.count * DVM_RECORD_SIZE;
    } else {
        return 0;
    }

    int ret = dvm_transport_send(&l->transport, head, head_size, body, size);
    if (ret < 0)
        return ret;
    l->tx_owner = owner;
#ifdef CONFIG_NSH_LIBRARY
    if (owner == TX_SHELL)
        dvm_shell_tx(&l->shell, true);
#endif
    if (pending)
        *pending = 0; /* Control bodies were copied by transport. */
    if (owner == TX_DATA)
        l->gap = false;
    return 0;
}
