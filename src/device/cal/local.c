#include "local.h"
#include "self.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>

enum cal_slot {
    CAL_IDLE,
    CAL_LOCAL,
    CAL_ABANDONED, /* The caller timed out; the service still owns the slot. */
    CAL_DONE,
    CAL_UART,
};

/* One mutex serializes reservation and completion. The condition variable
 * only wakes the NSH caller; the service reads the state without locking.
 */
static struct {
    pthread_mutex_t lock;
    pthread_cond_t completed;
    atomic_int state;
    struct dvm_cal_request request;
    uint8_t body[DVM_CAL_SNAPSHOT_SIZE];
    uint8_t body_size;
    struct dvm_cal_report report;
    int result;
    bool online;
} g_local = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .completed = PTHREAD_COND_INITIALIZER,
};

static bool expects_report(uint8_t op)
{
    return op == DVM_CMD_CALIBRATE || op == DVM_CMD_SELF_CAL;
}

static uint8_t reply_size(const struct dvm_cal_request* request)
{
    switch (request->op) {
    case DVM_CMD_GET_CALIBRATION:
        return DVM_CAL_SNAPSHOT_SIZE;
    case DVM_CMD_GET_SELF_CAL:
        if (request->value == UINT8_MAX)
            return DVM_CAL_SNAPSHOT_SIZE;
        return DVM_CAL_POINT_SIZE;
    case DVM_CMD_GET_CAL_POINT:
        return DVM_CAL_POINT_SIZE;
    default:
        return 0;
    }
}

static unsigned int timeout_seconds(const struct dvm_cal_request* request)
{
    if (request->op != DVM_CMD_SELF_CAL)
        return 12;
    if (request->rate_mhz <= DVM_SELF_LOW_RATE_MHZ)
        return 90;
    unsigned int seconds = 60 + 20480000ull / request->rate_mhz;
    return seconds < 90 ? 90 : seconds;
}

int dvm_cal_local_command(const struct dvm_cal_request* request,
    void* body)
{
    if (request->channel >= 2)
        return -EINVAL;
    struct timespec deadline;
    if (clock_gettime(CLOCK_MONOTONIC, &deadline) < 0)
        return -errno;
    deadline.tv_sec += timeout_seconds(request);
    int ret = 0;
    pthread_mutex_lock(&g_local.lock);
    if (!g_local.online) {
        ret = ENODEV;
    } else if (atomic_load(&g_local.state) != CAL_IDLE) {
        ret = EBUSY;
    } else {
        g_local.request = *request;
        atomic_store(&g_local.state, CAL_LOCAL);
        while (atomic_load(&g_local.state) == CAL_LOCAL && ret == 0)
            ret = pthread_cond_clockwait(&g_local.completed, &g_local.lock,
                CLOCK_MONOTONIC, &deadline);
        if (atomic_load(&g_local.state) == CAL_DONE) {
            ret = g_local.result;
            if (ret == 0 && body) {
                if (expects_report(request->op))
                    *(struct dvm_cal_report*)body = g_local.report;
                else if (g_local.body_size)
                    memcpy(body, g_local.body, g_local.body_size);
            }
            atomic_store(&g_local.state, CAL_IDLE);
        } else {
            atomic_store(&g_local.state, CAL_ABANDONED);
        }
    }
    pthread_mutex_unlock(&g_local.lock);
    return -ret;
}

bool dvm_cal_reserve_uart(void)
{
    pthread_mutex_lock(&g_local.lock);
    bool reserved = g_local.online && atomic_load(&g_local.state) == CAL_IDLE;
    if (reserved)
        atomic_store(&g_local.state, CAL_UART);
    pthread_mutex_unlock(&g_local.lock);
    return reserved;
}

static void wake_caller(int error)
{
    g_local.result = error;
    atomic_store(&g_local.state, CAL_DONE);
    pthread_cond_signal(&g_local.completed);
}

static void complete_locked(const struct dvm_cal_report* report)
{
    int state = atomic_load(&g_local.state);
    if (state == CAL_LOCAL) {
        if (report && expects_report(g_local.request.op)) {
            g_local.report = *report;
            wake_caller(0);
        } else {
            wake_caller(EIO);
        }
    } else if (state != CAL_DONE) {
        atomic_store(&g_local.state, CAL_IDLE);
    }
}

void dvm_cal_complete(const struct dvm_cal_report* report)
{
    pthread_mutex_lock(&g_local.lock);
    complete_locked(report);
    pthread_mutex_unlock(&g_local.lock);
}

void dvm_cal_local_online(bool online)
{
    pthread_mutex_lock(&g_local.lock);
    g_local.online = online;
    if (!online)
        complete_locked(NULL);
    pthread_mutex_unlock(&g_local.lock);
}

bool dvm_cal_local_request(struct dvm_cal_request* request)
{
    /* Only the service reads the request and completes a reservation. The
     * caller cannot replace the request before the service releases the slot.
     */
    int state = atomic_load(&g_local.state);
    if (state != CAL_LOCAL && state != CAL_ABANDONED)
        return false;
    *request = g_local.request;
    return true;
}

void dvm_cal_local_reply(int result, const void* body, uint8_t size)
{
    pthread_mutex_lock(&g_local.lock);
    int state = atomic_load(&g_local.state);
    if (state == CAL_LOCAL) {
        g_local.body_size = 0;
        if (result == 0) {
            if (expects_report(g_local.request.op) || size != reply_size(&g_local.request)
                || (size != 0 && !body)) {
                result = -EIO;
            } else if (size != 0) {
                memcpy(g_local.body, body, size);
                g_local.body_size = size;
            }
        }
        wake_caller(result < 0 ? -result : result);
    } else if (state == CAL_ABANDONED) {
        atomic_store(&g_local.state, CAL_IDLE);
    }
    pthread_mutex_unlock(&g_local.lock);
}
