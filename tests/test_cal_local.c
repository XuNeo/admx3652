#include "cal/local.h"

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

struct request {
    struct dvm_cal_request command;
    int result;
    struct dvm_cal_report report;
};

static bool expire_wait;
static unsigned int expected_timeout;

int __real_pthread_cond_clockwait(pthread_cond_t* cond, pthread_mutex_t* mutex,
    clockid_t clock, const struct timespec* deadline);

int __wrap_pthread_cond_clockwait(pthread_cond_t* cond, pthread_mutex_t* mutex,
    clockid_t clock, const struct timespec* deadline)
{
    const struct timespec expired = { 0 };
    if (expected_timeout) {
        struct timespec now;
        assert(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
        assert(deadline->tv_sec - now.tv_sec >= expected_timeout - 1);
        assert(deadline->tv_sec - now.tv_sec <= expected_timeout);
    }
    return __real_pthread_cond_clockwait(cond, mutex, clock,
        expire_wait ? &expired : deadline);
}

static void* request(void* arg)
{
    struct request* req = arg;
    req->result = dvm_cal_local_command(&req->command, &req->report);
    return NULL;
}

static void expect_pending(const struct dvm_cal_request* expected)
{
    for (unsigned int i = 0; i < 2000; i++) {
        struct dvm_cal_request pending;
        if (dvm_cal_local_request(&pending)) {
            assert(pending.op == expected->op && pending.channel == expected->channel);
            assert(pending.gain == expected->gain && pending.action == expected->action);
            assert(pending.value == expected->value);
            if (expected->op == DVM_CMD_SELF_CAL || expected->op == DVM_CMD_GET_SELF_CAL
                || expected->op == DVM_CMD_CLEAR_SELF_CAL)
                assert(pending.rate_mhz == expected->rate_mhz);
            else
                assert(pending.reference_uv == expected->reference_uv);
            return;
        }
        usleep(1000);
    }
    assert(false);
}

struct management {
    struct dvm_cal_request request;
    uint8_t body[DVM_CAL_SNAPSHOT_SIZE];
    int result;
};

static void* management_request(void* arg)
{
    struct management* req = arg;
    req->result = dvm_cal_local_command(&req->request, req->body);
    return NULL;
}

static void check_reply_size(uint8_t op, uint8_t slot, uint8_t size)
{
    struct management req = { .request = { .channel = 1, .op = op, .value = slot } };
    uint8_t payload[DVM_CAL_SNAPSHOT_SIZE];
    pthread_t caller;

    memset(req.body, 0xa5, sizeof(req.body));
    memset(payload, 0x7c, sizeof(payload));
    assert(pthread_create(&caller, NULL, management_request, &req) == 0);
    expect_pending(&req.request);
    dvm_cal_local_reply(0, size ? payload : NULL, size);
    assert(pthread_join(caller, NULL) == 0 && req.result == 0);
    for (size_t i = 0; i < sizeof(req.body); i++)
        assert(req.body[i] == (i < size ? 0x7c : 0xa5));
}

static void check_malformed_reply(void)
{
    struct management req = { .request = { .channel = 1, .op = DVM_CMD_GET_CAL_POINT } };
    const uint8_t payload[DVM_CAL_SNAPSHOT_SIZE + 1] = { 0 };
    static const uint8_t sizes[] = {
        DVM_CAL_POINT_SIZE - 1,
        DVM_CAL_SNAPSHOT_SIZE,
        DVM_CAL_SNAPSHOT_SIZE + 1,
        DVM_CAL_POINT_SIZE,
    };
    pthread_t caller;

    for (size_t i = 0; i < sizeof(sizes); i++) {
        memset(req.body, 0xa5, sizeof(req.body));
        assert(pthread_create(&caller, NULL, management_request, &req) == 0);
        expect_pending(&req.request);
        const void* body = sizes[i] == DVM_CAL_POINT_SIZE ? NULL : payload;
        dvm_cal_local_reply(0, body, sizes[i]);
        assert(pthread_join(caller, NULL) == 0);
        assert(req.result == -EIO);
        for (size_t j = 0; j < sizeof(req.body); j++)
            assert(req.body[j] == 0xa5);
    }
}

static void check_management(void)
{
    struct management req = { .request = { .channel = 1, .gain = 2, .op = DVM_CMD_GET_CAL_POINT, .value = 4 } };
    pthread_t caller;
    assert(pthread_create(&caller, NULL, management_request, &req) == 0);
    expect_pending(&req.request);
    assert(!dvm_cal_reserve_uart());
    uint8_t body[DVM_CAL_POINT_SIZE] = { 1, 2, 3, 4, 5, 6, 7, 5 };
    dvm_cal_local_reply(0, body, sizeof(body));
    assert(pthread_join(caller, NULL) == 0 && req.result == 0);
    assert(!memcmp(req.body, body, sizeof(body)));
    req.request.op = DVM_CMD_MANAGE_CAL;
    assert(pthread_create(&caller, NULL, management_request, &req) == 0);
    expect_pending(&req.request);
    dvm_cal_local_reply(-EINVAL, NULL, 0);
    assert(pthread_join(caller, NULL) == 0 && req.result == -EINVAL);
    expire_wait = true;
    assert(dvm_cal_local_command(&req.request, NULL) == -ETIMEDOUT);
    expire_wait = false;
    expect_pending(&req.request);
    dvm_cal_local_reply(0, NULL, 0);
    assert(dvm_cal_reserve_uart());
    dvm_cal_complete(NULL);
}

static void check_self_timeout(void)
{
    const uint32_t rates[] = { 120000, 1000000, 12500000 };
    const unsigned int timeouts[] = { 230, 90, 90 };
    struct dvm_cal_request req = { .op = DVM_CMD_SELF_CAL, .channel = 0 };
    expire_wait = true;
    for (unsigned int i = 0; i < sizeof(rates) / sizeof(rates[0]); i++) {
        req.rate_mhz = rates[i];
        expected_timeout = timeouts[i];
        assert(dvm_cal_local_command(&req, NULL) == -ETIMEDOUT);
        expect_pending(&req);
        assert(!dvm_cal_reserve_uart());
        dvm_cal_complete(NULL);
    }
    expected_timeout = 0;
    expire_wait = false;
}

int main(void)
{
    const struct dvm_cal_report report = { .raw_code = { 123, 456 } };
    struct request req = {
        .command = {
            .reference_uv = 2000009,
            .op = DVM_CMD_CALIBRATE,
            .channel = 1,
            .gain = DVM_CAL_GAIN_AUTO,
        },
    };
    const struct dvm_cal_request zero = { .op = DVM_CMD_CALIBRATE, .gain = DVM_CAL_GAIN_AUTO };
    struct dvm_cal_request invalid = zero;
    struct dvm_cal_report unused;
    struct dvm_cal_request pending;
    pthread_t caller;

    invalid.channel = 2;
    assert(dvm_cal_local_command(&zero, &unused) == -ENODEV);
    dvm_cal_local_online(true);
    assert(dvm_cal_local_command(&invalid, &unused) == -EINVAL);
    assert(dvm_cal_reserve_uart());
    assert(!dvm_cal_reserve_uart());
    assert(dvm_cal_local_command(&zero, &unused) == -EBUSY);
    assert(!dvm_cal_local_request(&pending));
    dvm_cal_complete(&report);

    assert(pthread_create(&caller, NULL, request, &req) == 0);
    expect_pending(&req.command);
    assert(dvm_cal_local_command(&zero, &unused) == -EBUSY);
    assert(!dvm_cal_reserve_uart());
    dvm_cal_complete(&report);
    assert(!dvm_cal_local_request(&pending));
    assert(pthread_join(caller, NULL) == 0);
    assert(req.result == 0 && req.report.raw_code[1] == 456);

    expire_wait = true;
    assert(dvm_cal_local_command(&req.command, &unused) == -ETIMEDOUT);
    expire_wait = false;
    expect_pending(&req.command);
    assert(dvm_cal_local_command(&zero, &unused) == -EBUSY);
    assert(!dvm_cal_reserve_uart());
    dvm_cal_complete(&report);
    assert(dvm_cal_reserve_uart());
    dvm_cal_complete(&report);

    assert(pthread_create(&caller, NULL, request, &req) == 0);
    expect_pending(&req.command);
    dvm_cal_local_online(false);
    assert(!dvm_cal_local_request(&pending));
    assert(pthread_join(caller, NULL) == 0 && req.result == -EIO);
    assert(dvm_cal_local_command(&zero, &unused) == -ENODEV);
    assert(!dvm_cal_reserve_uart());
    dvm_cal_local_online(true);
    assert(dvm_cal_reserve_uart());
    dvm_cal_local_online(false);
    dvm_cal_local_online(true);
    assert(dvm_cal_reserve_uart());
    dvm_cal_complete(&report);
    check_management();
    check_reply_size(DVM_CMD_GET_CALIBRATION, 0, DVM_CAL_SNAPSHOT_SIZE);
    check_reply_size(DVM_CMD_GET_CAL_POINT, 0, DVM_CAL_POINT_SIZE);
    check_reply_size(DVM_CMD_GET_SELF_CAL, UINT8_MAX, DVM_CAL_SNAPSHOT_SIZE);
    check_reply_size(DVM_CMD_GET_SELF_CAL, 0, DVM_CAL_POINT_SIZE);
    check_reply_size(DVM_CMD_MANAGE_CAL, 0, 0);
    check_malformed_reply();
    check_self_timeout();
    dvm_cal_local_online(false);
    puts("cal/local: NSH/UART exclusion, timeout, completion and shutdown passed");
    return 0;
}
