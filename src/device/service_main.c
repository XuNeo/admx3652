/****************************************************************************
 * src/device/service_main.c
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

#include <stdatomic.h>

#include "dac.h"
#include "dvm.h"
#include "log.h"

#ifdef CONFIG_NSH_LIBRARY
#include "nshlib/nshlib.h"

int dvm_init(int argc, char* argv[])
{
    (void)argc;
    (void)argv;
    /* Run board initialization and rcS once, without a console task. */
    nsh_initialize();
    return 0;
}
#endif

int main(int argc, char* argv[])
{
    static atomic_flag active = ATOMIC_FLAG_INIT;
    (void)argc;
    (void)argv;

    if (atomic_flag_test_and_set(&active)) {
        dvmwarn("dvm", "dvm_service is already running\n");
        return 1;
    }

    int ret = dvm_run();
    dvm_dac_deinitialize();
    if (ret < 0)
        dvmerror("dvm", "service stopped: %d\n", ret);
    atomic_flag_clear(&active);
    return ret < 0;
}
