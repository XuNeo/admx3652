/****************************************************************************
 * boards/src/stm32_ad7175.c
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

#include <nuttx/board.h>
#include <errno.h>
#include <debug.h>
#include <stdio.h>
#include <stdint.h>

#include <nuttx/arch.h>
#include <nuttx/board.h>
#include <nuttx/kmalloc.h>
#include <nuttx/spi/spi.h>

#include <arch/board/board.h>
#include <nuttx/analog/ad7175.h>

#include "stm32.h"
#include "hardware/stm32_exti.h"
#include "daq1000.h"

#ifdef CONFIG_ADC_AD7175

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

/**
 * Private data
 *
 */

static const uint32_t output_pins[] =
{
  GPIO_AD7175_SYNC,
  GPIO_FRONT_END_CH1,
  GPIO_FRONT_END_CH2,
  GPIO_MUX_CH1_BIT0,
  GPIO_MUX_CH1_BIT1,
  GPIO_MUX_CH1_BIT2,
  GPIO_MUX_CH2_BIT0,
  GPIO_MUX_CH2_BIT1,
  GPIO_MUX_CH2_BIT2,
  GPIO_GAIN_CH1_BIT0,
  GPIO_GAIN_CH1_BIT1,
  GPIO_GAIN_CH2_BIT0,
  GPIO_GAIN_CH2_BIT1,
  GPIO_SWITCH_SYNC,
};

static const uint32_t input_pins[] =
{
  GPIO_POWERGOOD_D2V5,
  GPIO_POWERGOOD_P22V,
  GPIO_POWERGOOD_A2V5,
  GPIO_EXT_CTRL,
};

/****************************************************************************
 * Public Functions
 ****************************************************************************/

void daq1000_mux_select(enum daq1000_chan_e chan, enum daq1000_mux_e mux)
{
  static const uint32_t gpio_mux[2][3] = {
    {
      GPIO_MUX_CH1_BIT0,
      GPIO_MUX_CH1_BIT1,
      GPIO_MUX_CH1_BIT2,
    },
    {
      GPIO_MUX_CH2_BIT0,
      GPIO_MUX_CH2_BIT1,
      GPIO_MUX_CH2_BIT2,
    },
  };

  stm32_gpiowrite(gpio_mux[chan][0], mux & 0x01);
  stm32_gpiowrite(gpio_mux[chan][1], mux & 0x02);
  stm32_gpiowrite(gpio_mux[chan][2], mux & 0x04);
}

void daq1000_gain_select(enum daq1000_chan_e chan, enum daq1000_gain_e gain)
{
  static const uint32_t gpio_mux[2][3] = {
    {
      GPIO_GAIN_CH1_BIT0,
      GPIO_GAIN_CH1_BIT1,
    },
    {
      GPIO_GAIN_CH2_BIT0,
      GPIO_GAIN_CH2_BIT1,
    },
  };

  stm32_gpiowrite(gpio_mux[chan][0], gain & 0x01);
  stm32_gpiowrite(gpio_mux[chan][1], gain & 0x02);
}

static int stm32_ad7175_irqattach(xcpt_t isr, void *arg)
{
  static bool attached;
  const uint32_t mask = STM32_EXTI_BIT(GPIO_AD7175_MISO & GPIO_PIN_MASK);
  int ret = OK;

  /* A pull-up keeps PA6 high while DOUT is high impedance. Keep the vector
   * registered once; on each sample only gate this line. Disable edge
   * detection during SPI so DOUT transitions don't pend the shared IRQ.
   */

  if (isr && !attached)
    {
      ret = stm32_gpiosetevent(GPIO_AD7175_MISO, false, true, false,
                              isr, arg);
      if (ret < 0)
        {
          return ret;
        }

      attached = true;
    }

  if (isr)
    {
      putreg32(mask, STM32_EXTI_PR);
      modifyreg32(STM32_EXTI_FTSR, 0, mask);
      modifyreg32(STM32_EXTI_IMR, 0, mask);
    }
  else if (attached)
    {
      modifyreg32(STM32_EXTI_IMR, mask, 0);
      modifyreg32(STM32_EXTI_FTSR, mask, 0);
      putreg32(mask, STM32_EXTI_PR);
    }

  return OK;
}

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

int board_ad7175_initialize(int busno)
{
  static struct ad7175_board_s board;
  struct spi_dev_s *spi;
  int ret;

  stm32_configgpio(GPIO_AD7175_SYNC);
  stm32_gpiowrite(GPIO_AD7175_SYNC, 1);

  for (int i = 0; i < sizeof(output_pins) / 4; i++)
    {
      stm32_configgpio(output_pins[i]);
    }

  for (int i = 0; i < sizeof(input_pins) / 4; i++)
    {
      stm32_configgpio(input_pins[i]);
    }

  daq1000_mux_select(DAQ1000_CH0, DAQ1000_MUX_REF);
  daq1000_mux_select(DAQ1000_CH1, DAQ1000_MUX_REF);

  daq1000_gain_select(DAQ1000_CH0, DAQ1000_GAIN_x1);
  daq1000_gain_select(DAQ1000_CH1, DAQ1000_GAIN_x1);


  /**
   * front end control GPIO
   */

  ainfo("initialize ad7175...\n");
  board.irqattach = stm32_ad7175_irqattach;

  /* Initialize SPI */

  spi = stm32_spibus_initialize(busno);
  if (!spi)
    {
      ret = -ENODEV;
      aerr("spi bus initialize failed, ret: %d.\n", ret);
      return ret;
    }

  stm32_configgpio(GPIO_AD7175_MISO);

  /* Then register the AD7175 */

  ret = ad7175_register("/dev/ad7175", spi, &board, SPIDEV_ADC(0));
  if (ret < 0)
    {
      aerr("Fail registering AD7175, ret: %d.\n", ret);
      return ret;
    }

  return ret;
}
#endif
