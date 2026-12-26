#include "transport.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#define DVM_UART_PATH "/dev/ttyS0"
#define DVM_HDLC_FLAG 0x7e
#define DVM_HDLC_ESCAPE 0x7d
#define DVM_HDLC_XOR 0x20

static bool io_retryable(int error)
{
    return error == EAGAIN || error == EWOULDBLOCK || error == EINTR;
}

static int decode_frame(const uint8_t* frame, size_t len)
{
    if (len <= DVM_FCS_SIZE) {
        return 0;
    }

    len -= DVM_FCS_SIZE;
    return dvm_wire_fcs16(frame, len) == dvm_get_le16(frame + len) ? (int)len : 0;
}

int dvm_transport_open(struct dvm_transport* t)
{
    struct termios tio = { 0 };
    int error;
    int fd;

    memset(t, 0, sizeof(*t));
    t->fd = -1;
    fd = open(DVM_UART_PATH, O_RDWR | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
    if (fd < 0) {
        return -errno;
    }

    if (tcgetattr(fd, &tio) == 0) {
        /* Binary 8N1, no flow control. Keep the board-configured baud. */

        tio.c_iflag = 0;
        tio.c_oflag = 0;
        tio.c_lflag = 0;
        tio.c_cflag &= ~(tcflag_t)(CSIZE | PARENB | PARODD | CSTOPB | CRTSCTS);
        tio.c_cflag |= CS8 | CLOCAL | CREAD;
        tio.c_cc[VMIN] = 1;
        tio.c_cc[VTIME] = 0;
        if (tcsetattr(fd, TCSANOW, &tio) == 0) {
            t->fd = fd;
            return 0;
        }
    }

    error = errno;
    close(fd);
    return -error;
}

void dvm_transport_close(struct dvm_transport* t)
{
    if (t->fd >= 0) {
        close(t->fd);
        t->fd = -1;
    }

    t->tx_head_len = 0;
    t->tx_data = NULL;
    t->rx_pos = t->rx_len = t->rx_used = 0;
    t->rx_escape = t->rx_discard = false;
}

int dvm_transport_fd(const struct dvm_transport* t)
{
    return t->fd;
}

bool dvm_transport_rx_buffered(const struct dvm_transport* t)
{
    return t->rx_pos < t->rx_len;
}

int dvm_transport_receive(struct dvm_transport* t,
    uint8_t out[DVM_COMMAND_MAX])
{
    if (!dvm_transport_rx_buffered(t)) {
        ssize_t n = read(t->fd, t->rx_chunk, sizeof(t->rx_chunk));
        if (n < 0)
            return io_retryable(errno) ? 0 : -errno;
        if (n == 0)
            return 0;

        t->rx_len = (uint8_t)n;
        t->rx_pos = 0;
    }

    while (dvm_transport_rx_buffered(t)) {
        uint8_t byte = t->rx_chunk[t->rx_pos++];

        if (byte == DVM_HDLC_FLAG) {
            int len = 0;
            if (!t->rx_escape && !t->rx_discard)
                len = decode_frame(t->rx_frame, t->rx_used);

            t->rx_used = 0;
            t->rx_escape = t->rx_discard = false;
            if (len > 0) {
                memcpy(out, t->rx_frame, (size_t)len);
                return len;
            }
        } else if (!t->rx_discard) {
            if (t->rx_escape) {
                t->rx_escape = false;
                byte ^= DVM_HDLC_XOR;
                if (byte != DVM_HDLC_FLAG && byte != DVM_HDLC_ESCAPE) {
                    t->rx_discard = true;
                    continue;
                }
            } else if (byte == DVM_HDLC_ESCAPE) {
                t->rx_escape = true;
                continue;
            }

            if (t->rx_used < sizeof(t->rx_frame)) {
                t->rx_frame[t->rx_used++] = byte;
            } else {
                t->rx_discard = true;
            }
        }
    }

    return 0;
}

bool dvm_transport_tx_busy(const struct dvm_transport* t)
{
    return t->tx_head_len != 0;
}

int dvm_transport_send(struct dvm_transport* t, const void* head,
    size_t head_len, const void* data, size_t data_len)
{
    uint16_t fcs;

    if (t->fd < 0) {
        return -EBADF;
    }

    if (dvm_transport_tx_busy(t)) {
        return -EBUSY;
    }

    if (head == NULL || head_len == 0 || head_len > DVM_RESPONSE_MAX) {
        return -EINVAL;
    }

    if (data_len > DVM_RECORD_SIZE * DVM_BATCH_RECORDS || (data_len && data == NULL)) {
        return -EINVAL;
    }

    memcpy(t->tx_head, head, head_len);
    fcs = dvm_wire_fcs16_update(DVM_FCS_INIT, t->tx_head, head_len);
    fcs = dvm_wire_fcs16_update(fcs, data, data_len) ^ DVM_FCS_XOR;
    dvm_put_le16(t->tx_fcs, fcs);
    t->tx_data = data;
    t->tx_data_len = (uint16_t)data_len;
    t->tx_offset = 0;
    t->tx_pos = t->tx_len = 0;
    t->tx_head_len = (uint8_t)head_len;
    return 0;
}

static void encode_chunk(struct dvm_transport* t)
{
    size_t body_end = t->tx_head_len + t->tx_data_len;
    size_t end = body_end + DVM_FCS_SIZE;
    uint8_t len = 0;

    while (t->tx_offset < end && len + 1u < sizeof(t->tx_chunk)) {
        size_t offset = t->tx_offset;
        const uint8_t* src;
        size_t count;

        if (offset < t->tx_head_len) {
            src = t->tx_head + offset;
            count = t->tx_head_len - offset;
        } else if (offset < body_end) {
            src = t->tx_data + (offset - t->tx_head_len);
            count = body_end - offset;
        } else {
            src = t->tx_fcs + (offset - body_end);
            count = end - offset;
        }

        /* Reserve two bytes before consuming an input byte so an escape
         * always fits. Partial UART writes resume from tx_pos.
         */

        for (size_t i = 0; i < count && len + 1u < sizeof(t->tx_chunk); i++) {
            uint8_t byte = src[i];
            if (byte == DVM_HDLC_FLAG || byte == DVM_HDLC_ESCAPE) {
                t->tx_chunk[len++] = DVM_HDLC_ESCAPE;
                byte ^= DVM_HDLC_XOR;
            }

            t->tx_chunk[len++] = byte;
            t->tx_offset++;
        }
    }

    if (t->tx_offset == end && len < sizeof(t->tx_chunk)) {
        t->tx_chunk[len++] = DVM_HDLC_FLAG;
        t->tx_offset++;
    }

    t->tx_pos = 0;
    t->tx_len = len;
}

int dvm_transport_advance(struct dvm_transport* t)
{
    size_t end;
    ssize_t n;

    if (!dvm_transport_tx_busy(t)) {
        return 0;
    }

    if (t->tx_pos == t->tx_len) {
        encode_chunk(t);
    }

    n = write(t->fd, t->tx_chunk + t->tx_pos, t->tx_len - t->tx_pos);
    if (n < 0)
        return io_retryable(errno) ? 0 : -errno;
    if (n == 0)
        return 0;

    t->tx_pos += n;
    end = t->tx_head_len + t->tx_data_len + DVM_FCS_SIZE;
    if (t->tx_pos == t->tx_len && t->tx_offset > end) {
        /* The final flag has been accepted by the tty driver. */

        t->tx_data = NULL;
        t->tx_head_len = 0;
    }

    return 0;
}
