/****************************************************************************
 * boards/src/daq1000.h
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

#ifndef __BOARDS_ARM_STM32_STM32F103_DAQ1000_H
#define __BOARDS_ARM_STM32_STM32F103_DAQ1000_H

/****************************************************************************
 * Included Files
 ****************************************************************************/

#include <nuttx/compiler.h>
#include <nuttx/config.h>
#include <stdint.h>

#include <arch/chip/chip.h>

#include "stm32.h"

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

/* procfs File System */

#ifdef CONFIG_FS_PROCFS
#ifdef CONFIG_NSH_PROC_MOUNTPOINT
#define STM32_PROCFS_MOUNTPOINT CONFIG_NSH_PROC_MOUNTPOINT
#else
#define STM32_PROCFS_MOUNTPOINT "/proc"
#endif
#endif

/* How many SPI modules does this chip support? The LM3S6918 supports 2 SPI
 * modules (others may support more -- in such case, the following must be
 * expanded).
 */

#if STM32_NSPI < 1
#undef CONFIG_STM32_SPI1
#undef CONFIG_STM32_SPI2
#elif STM32_NSPI < 2
#undef CONFIG_STM32_SPI2
#endif

/* GPIOs ********************************************************************/

/* LEDs */
#define GPIO_LED1             (GPIO_OUTPUT|GPIO_CNF_OUTPP|GPIO_MODE_50MHz|GPIO_OUTPUT_CLEAR| GPIO_PORTC|GPIO_PIN13)

/* BUTTONs */
#define GPIO_BTN_USER1        (GPIO_INPUT|GPIO_CNF_INFLOAT|GPIO_MODE_INPUT|GPIO_EXTI|GPIO_PORTA| GPIO_PIN0)
#define GPIO_BTN_USER2        (GPIO_INPUT|GPIO_CNF_INFLOAT|GPIO_MODE_INPUT|GPIO_EXTI|GPIO_PORTA| GPIO_PIN1)
#define MIN_IRQBUTTON         BUTTON_USER1
#define MAX_IRQBUTTON         BUTTON_USER2
#define NUM_IRQBUTTONS        (BUTTON_USER1 - BUTTON_USER2 + 1)

/* SPI chip selects */
#define GPIO_AD7175_CS        (GPIO_OUTPUT|GPIO_CNF_OUTPP|GPIO_MODE_50MHz|GPIO_OUTPUT_SET| GPIO_PORTA|GPIO_PIN3)
#define GPIO_AD5121_CS        (GPIO_OUTPUT|GPIO_CNF_OUTPP|GPIO_MODE_50MHz|GPIO_OUTPUT_SET| GPIO_PORTB|GPIO_PIN2)

/* AD7175 */
#define GPIO_AD7175_MISO      (GPIO_INPUT|GPIO_CNF_INPULLUP|GPIO_PORTA|GPIO_PIN6)
#define GPIO_AD7175_SYNC      (GPIO_OUTPUT|GPIO_CNF_OUTPP|GPIO_MODE_50MHz|GPIO_OUTPUT_SET| GPIO_PORTC|GPIO_PIN15)
#define GPIO_FRONT_END_CH1    (GPIO_OUTPUT|GPIO_CNF_OUTPP|GPIO_MODE_50MHz|GPIO_OUTPUT_SET| GPIO_PORTC|GPIO_PIN13)
#define GPIO_FRONT_END_CH2    (GPIO_OUTPUT|GPIO_CNF_OUTPP|GPIO_MODE_50MHz|GPIO_OUTPUT_SET| GPIO_PORTC|GPIO_PIN14)
#define GPIO_MUX_CH2_BIT0     (GPIO_OUTPUT|GPIO_CNF_OUTPP|GPIO_MODE_50MHz|GPIO_OUTPUT_CLEAR| GPIO_PORTB|GPIO_PIN12)
#define GPIO_MUX_CH2_BIT1     (GPIO_OUTPUT|GPIO_CNF_OUTPP|GPIO_MODE_50MHz|GPIO_OUTPUT_CLEAR| GPIO_PORTB|GPIO_PIN11)
#define GPIO_MUX_CH2_BIT2     (GPIO_OUTPUT|GPIO_CNF_OUTPP|GPIO_MODE_50MHz|GPIO_OUTPUT_SET| GPIO_PORTB|GPIO_PIN10)
#define GPIO_MUX_CH1_BIT0     (GPIO_OUTPUT|GPIO_CNF_OUTPP|GPIO_MODE_50MHz|GPIO_OUTPUT_CLEAR| GPIO_PORTB|GPIO_PIN15)
#define GPIO_MUX_CH1_BIT1     (GPIO_OUTPUT|GPIO_CNF_OUTPP|GPIO_MODE_50MHz|GPIO_OUTPUT_CLEAR| GPIO_PORTB|GPIO_PIN14)
#define GPIO_MUX_CH1_BIT2     (GPIO_OUTPUT|GPIO_CNF_OUTPP|GPIO_MODE_50MHz|GPIO_OUTPUT_SET| GPIO_PORTB|GPIO_PIN13)
#define GPIO_GAIN_CH1_BIT0    (GPIO_OUTPUT|GPIO_CNF_OUTPP|GPIO_MODE_50MHz|GPIO_OUTPUT_CLEAR| GPIO_PORTB|GPIO_PIN5)
#define GPIO_GAIN_CH1_BIT1    (GPIO_OUTPUT|GPIO_CNF_OUTPP|GPIO_MODE_50MHz|GPIO_OUTPUT_CLEAR| GPIO_PORTB|GPIO_PIN4)
#define GPIO_GAIN_CH2_BIT1    (GPIO_OUTPUT|GPIO_CNF_OUTPP|GPIO_MODE_50MHz|GPIO_OUTPUT_CLEAR| GPIO_PORTB|GPIO_PIN7)
#define GPIO_GAIN_CH2_BIT0    (GPIO_OUTPUT|GPIO_CNF_OUTPP|GPIO_MODE_50MHz|GPIO_OUTPUT_CLEAR| GPIO_PORTB|GPIO_PIN6)
#define GPIO_SWITCH_SYNC      (GPIO_OUTPUT|GPIO_CNF_OUTPP|GPIO_MODE_50MHz|GPIO_OUTPUT_SET| GPIO_PORTB|GPIO_PIN1)
#define GPIO_POWERGOOD_D2V5   (GPIO_INPUT|GPIO_CNF_INPULLUP|GPIO_PORTA|GPIO_PIN11)
#define GPIO_POWERGOOD_P22V   (GPIO_INPUT|GPIO_CNF_INPULLUP|GPIO_PORTA|GPIO_PIN12)
#define GPIO_POWERGOOD_A2V5   (GPIO_INPUT|GPIO_CNF_INPULLUP|GPIO_PORTA|GPIO_PIN15)
#define GPIO_EXT_CTRL         (GPIO_INPUT|GPIO_CNF_INPULLUP|GPIO_PORTB|GPIO_PIN3)

/* STM32 ADC for power monitor */
#define GPIO_ADC_N2P5_CM      (GPIO_INPUT|GPIO_CNF_INPULLUP|GPIO_PORTA|GPIO_PIN0)
#define GPIO_ADC_N22V_CM      (GPIO_INPUT|GPIO_CNF_INPULLUP|GPIO_PORTA|GPIO_PIN1)
#define GPIO_ADC_N2P5_PG      (GPIO_INPUT|GPIO_CNF_INPULLUP|GPIO_PORTA|GPIO_PIN2)
#define GPIO_ADC_N22V_PG      (GPIO_INPUT|GPIO_CNF_INPULLUP|GPIO_PORTA|GPIO_PIN4)

/* PWM Configuration */
#define DAQ1000_PWMTIMER      3
#define DAQ1000_PWMCHANNEL    3

/* GPIO pins used by the GPIO Subsystem */
#define BOARD_NGPIOIN         1 /* Amount of GPIO Input pins */
#define BOARD_NGPIOOUT        1 /* Amount of GPIO Output pins */
#define BOARD_NGPIOINT        1 /* Amount of GPIO Input w/ Interruption pins */
#define GPIO_IN1              (GPIO_INPUT|GPIO_CNF_INFLOAT|GPIO_PORTA|GPIO_PIN0)
#define GPIO_OUT1             (GPIO_OUTPUT|GPIO_CNF_OUTPP|GPIO_MODE_50MHz|GPIO_OUTPUT_SET| GPIO_PORTA|GPIO_PIN1)
#define GPIO_INT1             (GPIO_INPUT|GPIO_CNF_INFLOAT|GPIO_PORTA|GPIO_PIN2)

/****************************************************************************
 * Public Function Prototypes
 ****************************************************************************/

#ifndef __ASSEMBLY__

/****************************************************************************
 * Name: stm32_bringup
 *
 * Description:
 *   Perform architecture specific initialization
 *
 *   CONFIG_BOARDCTL=y:
 *     If CONFIG_NSH_ARCHINITIALIZE=y:
 *       Called from the NSH library (or other application)
 *     Otherwise, assumed to be called from some other application.
 *
 *   Otherwise CONFIG_BOARD_LATE_INITIALIZE=y:
 *     Called from board_late_initialize().
 *
 *   Otherwise, bad news:  Never called
 *
 ****************************************************************************/

int stm32_bringup(void);

/****************************************************************************
 * Name: stm32_gpio_initialize
 *
 * Description:
 *   Initialize GPIO drivers for use with /apps/examples/gpio
 *
 ****************************************************************************/

#ifdef CONFIG_DEV_GPIO
int stm32_gpio_initialize(void);
#endif

/****************************************************************************
 * Name: stm32_adc_setup
 *
 * Description:
 *   Initialize ADC and register the ADC driver.
 *
 ****************************************************************************/

#ifdef CONFIG_ADC
int stm32_adc_setup(void);
#endif

#ifdef CONFIG_ADC_AD7175
int board_ad7175_initialize(int busno);
#endif

#ifdef CONFIG_DAC_AD5121
int board_ad5121_initialize(int busno);
#endif

/****************************************************************************
 * Name: stm32_spidev_initialize
 *
 * Description:
 *   Called to configure SPI chip select GPIO pins for the Hy-Mini STM32v
 *   board.
 *
 ****************************************************************************/

void stm32_spidev_initialize(void);

/****************************************************************************
 * Name: stm32_mmcsd_initialize
 *
 * Description:
 *   Initializes SPI-based SD card
 *
 ****************************************************************************/

#ifdef CONFIG_MMCSD
int stm32_mmcsd_initialize(int minor);
#endif

/****************************************************************************
 * Name: stm32_w25initialize
 *
 * Description:
 *   Called to initialize Winbond W25 memory
 *
 ****************************************************************************/

int stm32_w25initialize(int minor);

/****************************************************************************
 * Name: stm32_rgbled_setup
 *
 * Description:
 *   This function is called by board initialization logic to configure the
 *   RGB LED driver.  This function will register the driver as /dev/rgbled0.
 *
 * Input Parameters:
 *   None
 *
 * Returned Value:
 *   Zero is returned on success.  Otherwise, a negated errno value is
 *   returned to indicate the nature of the failure.
 *
 ****************************************************************************/

#ifdef CONFIG_RGBLED
int stm32_rgbled_setup(void);
#endif

/****************************************************************************
 * Name: stm32_mcp2515initialize
 *
 * Description:
 *   Initialize and register the MCP2515 CAN driver.
 *
 ****************************************************************************/

#ifdef CONFIG_CAN_MCP2515
int stm32_mcp2515initialize(const char *devpath);
#endif

/****************************************************************************
 * Name: stm32_usbinitialize
 *
 * Description:
 *   Called to setup USB-related GPIO pins for the Hy-Mini STM32v board.
 *
 ****************************************************************************/

void stm32_usbinitialize(void);

/****************************************************************************
 * Name: stm32_pwm_setup
 *
 * Description:
 *   Initialize PWM and register the PWM device.
 *
 ****************************************************************************/

#ifdef CONFIG_PWM
int stm32_pwm_setup(void);
#endif

/****************************************************************************
 * Name: stm32_hyt271initialize
 *
 * Description:
 *   Function used to initialize HYT271 snesors on a i2c bus
 *
 * Parameter:
 *   devno   - First character device number
 *
 * Return
 *   Error or number of device that have been successfully registered.
 *
 ****************************************************************************/

#ifdef CONFIG_SENSORS_HYT271
int stm32_hyt271initialize(int devno);
#endif

/****************************************************************************
 * Name: stm32_ds18b20initialize
 *
 * Description:
 *   Function used to initialize DS18B20 snesors on a 1wire bus
 *
 * Parameter:
 *   devno   - First character device number
 *
 * Return
 *   Error or number of device that have been successfully registered.
 *
 ****************************************************************************/

#ifdef CONFIG_SENSORS_DS18B20
int stm32_ds18b20initialize(int devno);
#endif

/****************************************************************************
 * Name: stm32_mfrc522initialize
 *
 * Description:
 *   Function used to initialize the MFRC522 RFID Transceiver
 *
 ****************************************************************************/

#ifdef CONFIG_CL_MFRC522
int stm32_mfrc522initialize(const char *devpath);
#endif

#ifdef CONFIG_DAQ1000_PROGMEM_MTD
int stm32_progmem_init(void);
#endif

#endif /* __ASSEMBLY__ */
#endif /* __BOARDS_ARM_STM32_STM32F103_DAQ1000_H */
