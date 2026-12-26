/****************************************************************************
 * boards/src/stm32_ioctl.c
 *
 * Licensed to the Apache Software Foundation (ASF) under one or more
 * contributor license agreements.  See the NOTICE file distributed with
 * this work for additional information regarding copyright ownership.  The
 * ASF licenses this file to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance with the
 * License.  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS, WITHOUT
 * WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.  See the
 * License for the specific language governing permissions and limitations
 * under the License.
 *
 ****************************************************************************/

/****************************************************************************
 * Included Files
 ****************************************************************************/

#include <nuttx/config.h>

#include <sys/types.h>
#include <sys/boardctl.h>
#include <stdint.h>
#include <errno.h>

#include <arch/board/board.h>
#include <nuttx/board.h>

#include "daq1000.h"

#ifdef CONFIG_BOARDCTL_IOCTL

/****************************************************************************
 * Public Functions
 ****************************************************************************/

#ifdef CONFIG_ADC_AD7175
void daq1000_mux_select(enum daq1000_chan_e chan, enum daq1000_mux_e mux);
void daq1000_gain_select(enum daq1000_chan_e chan, enum daq1000_gain_e gain);
#endif

/****************************************************************************
 * Name: board_ioctl
 *
 * Description:
 *   The "landing site" for much of the boardctl() interface. Generic board-
 *   control functions invoked via ioctl() get routed through here.
 *
 *   Since we don't do anything unusual at the moment, this function
 *   accomplishes nothing except avoid a missing-function linker error if
 *   CONFIG_BOARDCTL_IOCTL is selected.
 *
 * Input Parameters:
 *   cmd - IOCTL command being requested.
 *   arg - Arguments for the IOCTL.
 *
 ****************************************************************************/

int board_ioctl(unsigned int cmd, uintptr_t arg)
{
  switch (cmd)
    {
      case BOARDIOC_SET_DAQ1000_MUX:
        {
          struct daq1000_set_para_s* para = (void*)(uintptr_t)arg;
          daq1000_mux_select(para->chan, para->mux);
          break;
        }

      case BOARDIOC_SET_DAQ1000_GAIN:
        {
          struct daq1000_set_para_s* para = (void*)(uintptr_t)arg;
          daq1000_gain_select(para->chan, para->gain);
          break;
        }

      default:
        return -ENOTTY;
    }

  return OK;
}

#endif /* CONFIG_BOARDCTL_IOCTL */
