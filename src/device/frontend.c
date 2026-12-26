#include <nuttx/config.h>

#include <sys/boardctl.h>

#include "frontend.h"

void daq1000_gain_set(daq1000_chan_t chan, daq1000_gain_t gain)
{
    struct daq1000_set_para_s para = { .chan = chan, .gain = gain };

    boardctl(BOARDIOC_SET_DAQ1000_GAIN, (uintptr_t)&para);
}

void daq1000_mux_set(daq1000_chan_t chan, daq1000_mux_t mux)
{
    struct daq1000_set_para_s para = { .chan = chan, .mux = mux };

    boardctl(BOARDIOC_SET_DAQ1000_MUX, (uintptr_t)&para);
}
