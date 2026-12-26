/****************************************************************************
 * boards/src/stm32_progmem.c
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

#include <nuttx/progmem.h>
#include <nuttx/drivers/drivers.h>
#include <nuttx/mtd/mtd.h>

#include "arm_internal.h"
#include "daq1000.h"

/****************************************************************************
 * Public Functions
 ****************************************************************************/

/****************************************************************************
 * Name: stm32_progmem_init
 *
 *   Register the Progmem partition as /dev/flash.
 *
 * Input Parameters:
 *   None
 *
 * Returned Value:
 *   0 if success or a negative value if fail.
 *
 ****************************************************************************/

int stm32_progmem_init(void)
{
  struct mtd_dev_s *mtd;
  ssize_t startblock;
  size_t offset = CONFIG_PROGMEM_OFFSET * 1024u;
  size_t size = CONFIG_PROGMEM_SIZE * 1024u;
  size_t address = up_progmem_getaddress(0) + offset;
  size_t pagesize = up_progmem_pagesize(0);
  uintptr_t image_end = (uintptr_t)_DATA_INIT +
                        ((uintptr_t)_END_DATA - (uintptr_t)_START_DATA);

  /* A configurable partition must not overlap the firmware image. */

  if (address < image_end)
    {
      return -EINVAL;
    }

  startblock = up_progmem_getpage(address);
  if (startblock < 0)
    {
      return startblock;
    }

  mtd = progmem_initialize();
  if (mtd == NULL)
    {
      return -EIO;
    }

  mtd = mtd_partition(mtd, startblock, size / pagesize);
  if (mtd == NULL)
    {
      return -EIO;
    }

  return register_mtddriver("/dev/flash", mtd, 0, NULL);
}
