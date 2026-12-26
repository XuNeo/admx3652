#include <assert.h>
#include <errno.h>

#include "cal/calibration.h"
#include "link.h"

int main(void)
{
    struct dvm_link link = { .transport.fd = 7 };
    struct pollfd uart;
    struct pollfd shell;

    assert(dvm_link_poll(&link, &uart, &shell, -1) == -1);
    assert(uart.fd == 7 && uart.events == POLLIN && shell.fd == -1);

    const uint8_t ops[] = { DVM_CMD_SHELL_OPEN, DVM_CMD_SHELL_INPUT, DVM_CMD_SHELL_CLOSE };
    for (unsigned i = 0; i < sizeof(ops); i++) {
        const uint8_t msg[] = { DVM_TYPE_COMMAND | ops[i], 42, 'a' };
        assert(dvm_link_shell(&link, msg, 1) == -EINVAL);
        assert(!link.immediate[0]);
        assert(dvm_link_shell(&link, msg, ops[i] == DVM_CMD_SHELL_INPUT ? 3 : 2) == -EINVAL);
        assert(link.immediate[0] == (DVM_TYPE_RESPONSE | DVM_RESULT_INVALID));
        assert(link.immediate[1] == 42 && dvm_link_enabled(&link) && !link.gap);
        assert(dvm_link_poll(&link, &uart, &shell, -1) == 0);
        link.immediate[0] = 0;
    }

    /* The UART must still get its calibration reply without a local waiter. */
    struct dvm_calibration cal = { .request = { .op = DVM_CMD_SELF_CAL, .channel = 1 } };
    cal.self_report.reason = DVM_CAL_OK;
    cal.self_job.candidate.rate_mhz = 12500000;
    uint8_t body[DVM_SELF_REPORT_SIZE];
    uint8_t size;
    bool local;
    bool replay;
    assert(dvm_cal_finish(&cal, body, &size, &local, &replay) == DVM_RESULT_OK);
    assert(!local && replay && cal.request.op == 0);
    assert(size == sizeof(body) && body[0] == DVM_CAL_OK && body[5] == 1);
    assert(dvm_get_le32(body + 1) == 12500000);
    return 0;
}
