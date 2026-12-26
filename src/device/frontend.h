#pragma once

#include <arch/board/board.h>

void daq1000_gain_set(daq1000_chan_t chan, daq1000_gain_t gain);
void daq1000_mux_set(daq1000_chan_t chan, daq1000_mux_t mux);
