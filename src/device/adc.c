#include "adc.h"

#include <debug.h>
#include <errno.h>
#include <fcntl.h>

#include <nuttx/analog/ad7175.h>
#include <nuttx/analog/adc.h>
#include <nuttx/timers/pwm.h>
#include <unistd.h>

#include <sys/ioctl.h>

#include "log.h"
#include "rate.h"

#define error(format, ...) dvmerror("adc", format, ##__VA_ARGS__)
#define debug(format, ...) dvmdebug("adc", format, ##__VA_ARGS__)

#define AD7175_CONTINUOUS_MODE 1

#define DVM_ADC_OFFSET_DEFAULT 0x800000u
#define DVM_ADC_GAIN_DEFAULT 0x555555u

#define AD7175_FILTER_DEFAULT AD7175_FILTER_ORDER_SINC5 | AD7175_FILTER_ODR_5

struct dvm_adc_s {
    int fd;
    int clock_fd;

    dvm_adc_early_cb_t early_cb;

    bool chancfg_update[AD7175_CHAN_COUNT];
    ad7175_chancfg_t chancfg[AD7175_CHAN_COUNT];
    bool sampling;
};

static dvm_adc_t g_adc = { .fd = -1, .clock_fd = -1 };
static const ad7175_input_t channel_table[2][2] = {
    { AD7175_INPUT_AIN2, AD7175_INPUT_AIN3 },
    { AD7175_INPUT_AIN1, AD7175_INPUT_AIN0 },
};

static int ad7175_flush_chancfg(dvm_adc_t* adc, uint8_t slot)
{
    int ret;

    if (!adc->chancfg_update[slot])
        return OK;

    ret = ioctl(adc->fd, ANIOC_AD7175_CHAN_CONFIG, &adc->chancfg[slot]);
    if (ret < 0) {
        return -errno;
    }

    adc->chancfg_update[slot] = false;

    return ret;
}

static int ad7175_start(dvm_adc_t* adc, uint32_t mode)
{
    int ret;

    ret = ioctl(adc->fd, ANIOC_AD7175_START, mode);
    if (ret < 0) {
        return -errno;
    }

    return OK;
}

static int ad7175_stop(dvm_adc_t* adc)
{
    int ret;

    ret = ioctl(adc->fd, ANIOC_AD7175_STOP, NULL);
    if (ret < 0) {
        return -errno;
    }

    return OK;
}

static int ad7175_extclk_setup(dvm_adc_t* adc)
{
    struct pwm_info_s pwm = { 0 };
    int fd;
    int ret;

    /* NuttX task_spawn reopens inherited device descriptors in the child. */
    fd = open("/dev/pwm0", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        error("pwm0 open failed: %d\n", errno);
        return -errno;
    }

    pwm.frequency = 16000000;
    pwm.channels[0].channel = CONFIG_STM32_TIM3_CHANNEL;
    pwm.channels[0].duty = 32768;
    ret = ioctl(fd, PWMIOC_SETCHARACTERISTICS, &pwm);
    if (ret >= 0)
        ret = ioctl(fd, PWMIOC_START, 0);
    if (ret < 0) {
        ret = -errno;
        close(fd);
        return ret;
    }

    adc->clock_fd = fd;
    return 0;
}

static int ad7175_adc_config(dvm_adc_t* adc, ad7175_config_t* mode)
{
    int ret;
    ret = ioctl(adc->fd, ANIOC_AD7175_CONFIG, mode);
    if (ret < 0) {
        return -errno;
    }

    return ret;
}

static void ad7175_early_cb(ad7175_chan_t slot)
{
    if (g_adc.early_cb)
        g_adc.early_cb(slot);
}

int dvm_adc_initialize(dvm_adc_t** out)
{
    dvm_adc_t* adc = &g_adc;
    int ret;

    adc->fd = open("/dev/ad7175", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (adc->fd < 0)
        return -errno;

    ret = ad7175_stop(adc);
    if (ret < 0)
        goto fail;
    adc->sampling = false;
    adc->early_cb = NULL;

    /* All scan sources use the same ADC register baseline. */
    for (int i = 0; i < AD7175_CHAN_COUNT; i++) {
        int ch = i & 1;
        adc->chancfg[i] = (ad7175_chancfg_t) {
            .chan = i,
            .input_p = channel_table[ch][0],
            .input_n = channel_table[ch][1],
            .filter = AD7175_FILTER_DEFAULT,
            .setup = AD7175_SETUP_BIPOLAR | AD7175_SETUP_REF_EXTERNAL,
            .offset = DVM_ADC_OFFSET_DEFAULT,
            .gain = DVM_ADC_GAIN_DEFAULT,
        };
        adc->chancfg_update[i] = true;
        ret = ad7175_flush_chancfg(adc, i);
        if (ret < 0)
            goto fail;
    }

    ret = dvm_adc_set_delay(adc, false);
    if (ret < 0)
        goto fail;
    ret = ad7175_extclk_setup(adc);
    if (ret < 0)
        goto fail;

    *out = adc;
    return 0;

fail:
    close(adc->fd);
    adc->fd = -1;
    return ret;
}

void dvm_adc_deinitialize(dvm_adc_t* adc)
{
    close(adc->fd);
    ioctl(adc->clock_fd, PWMIOC_STOP, 0);
    close(adc->clock_fd);
    adc->fd = -1;
    adc->clock_fd = -1;
    adc->sampling = false;
    adc->early_cb = NULL;
}

float dvm_adc_set_sample_rate(dvm_adc_t* adc, uint8_t slot, float request)
{
    float actual;
    uint8_t odr = dvm_rate_resolve(request, &actual);

    ad7175_chancfg_t* chancfg;
    chancfg = &adc->chancfg[slot];
    chancfg->filter = AD7175_FILTER_ORDER_SINC5 | odr;
    adc->chancfg_update[slot] = true;
    debug("CH%d set %.2f, real: %.2f SPS, odr: %d\n", slot, request,
        actual, odr);
    return actual;
}

void dvm_adc_chan_enable(dvm_adc_t* adc, uint8_t slot, bool enable)
{
    if (adc->chancfg[slot].enable == enable) {
        debug("CH%d already set.\n", slot);
        return;
    }

    debug("%s CH%d\n", enable ? "enable" : "disable", slot);
    ad7175_chancfg_t* chancfg = &adc->chancfg[slot];

    chancfg->enable = enable;
    adc->chancfg_update[slot] = true;
}

void dvm_adc_slot_configure(dvm_adc_t* adc, uint8_t slot, uint8_t path)
{
    ad7175_chancfg_t* cfg = &adc->chancfg[slot];
    cfg->input_p = channel_table[path][0];
    cfg->input_n = channel_table[path][1];
    adc->chancfg_update[slot] = true;
}

int dvm_adc_stop(dvm_adc_t* adc)
{
    if (!adc->sampling)
        return 0;

    int ret = ad7175_stop(adc);
    if (ret == 0) {
        adc->sampling = false;
        adc->early_cb = NULL;
    }
    return ret;
}

int dvm_adc_fd(const dvm_adc_t* adc)
{
    return adc->fd;
}

ssize_t dvm_adc_read(dvm_adc_t* adc, void* buf, size_t bytes)
{
    ssize_t rd = read(adc->fd, buf, bytes);
    if (rd < 0)
        return -errno;
    if (rd % sizeof(struct adc_msg_s) != 0)
        return -EPROTO;
    return rd;
}

int dvm_adc_flush_config(dvm_adc_t* adc)
{
    for (int i = 0; i < AD7175_CHAN_COUNT; i++) {
        int ret = ad7175_flush_chancfg(adc, i);
        if (ret < 0)
            return ret;
    }
    return 0;
}

int dvm_adc_start(dvm_adc_t* adc, dvm_adc_early_cb_t early_cb)
{
    int ret = dvm_adc_flush_config(adc);
    if (ret < 0)
        return ret;

    /* CONFIG has gated sample delivery. Drop the previous FIFO before START
     * re-arms DRDY and begins a new conversion.
     */
    ret = dvm_adc_reset_fifo(adc);
    if (ret < 0)
        return ret;

    adc->early_cb = early_cb;
    ret = ad7175_start(adc, AD7175_CONTINUOUS_MODE);
    if (ret >= 0)
        adc->sampling = true;
    else
        adc->early_cb = NULL;
    return ret;
}

int dvm_adc_reset_fifo(dvm_adc_t* adc)
{
    return ioctl(adc->fd, ANIOC_RESET_FIFO, 0) < 0 ? -errno : 0;
}

int dvm_adc_set_delay(dvm_adc_t* adc, bool delay)
{
    ad7175_config_t cfg = {
        .clock_sel = AD7175_CLOCK_EXT,
        .delay = delay ? AD7175_DELAY_1MS : AD7175_DELAY_DISABLE,
        .single_cycle = true,
        .early_cb = ad7175_early_cb,
    };
    return ad7175_adc_config(adc, &cfg);
}
