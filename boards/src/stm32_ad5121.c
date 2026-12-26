/****************************************************************************
 * boards/src/stm32_ad5121.c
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
#include <errno.h>
#include <debug.h>
#include <stdio.h>
#include <stdint.h>

#include <nuttx/arch.h>
#include <nuttx/board.h>
#include <nuttx/kmalloc.h>
#include <nuttx/spi/spi.h>

#include <nuttx/analog/dac.h>

#include "stm32.h"
#include "daq1000.h"

#ifdef CONFIG_DAC_AD5121

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

/****************************************************************************
 * Name: board_ad7175_initialize
 *
 * Description:
 *   Initialize and register the AD7175 Sensor driver.
 *
 * Input Parameters:
 *   busno - The SPI bus number
 *
 * Returned Value:
 *   Zero (OK) on success; a negated errno value on failure.
 *
 ****************************************************************************/

int board_ad5121_initialize(int busno)
{
  struct spi_dev_s *spi;
  struct dac_dev_s *dac;
  int ret;

  /* Initialize SPI */

  spi = stm32_spibus_initialize(busno);
  if (!spi)
    {
      ret = -ENODEV;
      aerr("spi bus initialize failed, ret: %d.\n", ret);
      return ret;
    }

  ainfo("initialize ad5121...\n");
  dac = ad5121_initialize(spi, SPIDEV_DAC(0));
  if (dac == NULL)
    {
      aerr("failed to initialize ad5121.");
        return ERROR;
    }

  ret = dac_register("/dev/dac0", dac);
  if (ret != OK)
    {
        aerr("failed to register dac device: %d\n", ret);
    }

  return ret;
}

#endif /* CONFIG_DAC_AD5121 */
