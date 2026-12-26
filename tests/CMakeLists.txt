cmake_minimum_required(VERSION 3.16)
project(dvm_host_tests LANGUAGES C)

include(CTest)
if(BUILD_TESTING AND CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  # These tests use assert for both checks and operations under test.
  add_compile_options(-UNDEBUG)
endif()
add_subdirectory(../src/wire wire)
if(BUILD_TESTING)
  find_package(Python3 3.10 REQUIRED COMPONENTS Interpreter)
  add_test(NAME sdk.session
    COMMAND ${CMAKE_COMMAND} -E env
      "PYTHONPATH=${CMAKE_CURRENT_SOURCE_DIR}/../sdk/sdk"
      ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/run_sdk_tests.py")
  add_executable(test_cal_external test_cal_external.c ../src/device/cal/external.c)
  target_include_directories(test_cal_external PRIVATE ../src/device ../src/wire)
  add_test(NAME device.cal.external COMMAND test_cal_external)
  add_executable(test_cal_self test_cal_self.c ../src/device/cal/self.c)
  target_include_directories(test_cal_self PRIVATE ../src/device ../src/wire)
  add_test(NAME device.cal.self COMMAND test_cal_self)
  add_executable(test_rate test_rate.c ../src/device/rate.c)
  target_include_directories(test_rate PRIVATE ../src/device)
  target_link_libraries(test_rate PRIVATE m)
  add_test(NAME device.rate COMMAND test_rate)
  add_executable(test_cal_voltage test_cal_voltage.c ../src/device/cal/voltage.c)
  target_include_directories(test_cal_voltage PRIVATE ../src/device ../src/wire)
  target_link_libraries(test_cal_voltage PRIVATE m)
  add_test(NAME device.cal.voltage COMMAND test_cal_voltage)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    foreach(module calibration measurement shell_module link)
      add_test(NAME device.${module}
        COMMAND ${CMAKE_COMMAND} -E env "CC=${CMAKE_C_COMPILER}" "CFLAGS=${CMAKE_C_FLAGS}"
                sh "${CMAKE_CURRENT_SOURCE_DIR}/run_${module}_test.sh")
    endforeach()
    add_test(NAME device.no_nsh
      COMMAND ${CMAKE_COMMAND} -E env "CC=${CMAKE_C_COMPILER}" "CFLAGS=${CMAKE_C_FLAGS}"
              sh "${CMAKE_CURRENT_SOURCE_DIR}/run_link_test.sh" no_nsh)
    add_test(NAME device.shell
      COMMAND ${CMAKE_COMMAND} -E env "CC=${CMAKE_C_COMPILER}" "CFLAGS=${CMAKE_C_FLAGS}"
              sh "${CMAKE_CURRENT_SOURCE_DIR}/run_data_path_test.sh" shell)
    add_test(NAME device.service_loop
      COMMAND ${CMAKE_COMMAND} -E env "CC=${CMAKE_C_COMPILER}" "CFLAGS=${CMAKE_C_FLAGS}"
              sh "${CMAKE_CURRENT_SOURCE_DIR}/run_service_loop_test.sh")
    add_test(NAME device.data_path
      COMMAND ${CMAKE_COMMAND} -E env "CC=${CMAKE_C_COMPILER}" "CFLAGS=${CMAKE_C_FLAGS}"
              sh "${CMAKE_CURRENT_SOURCE_DIR}/run_data_path_test.sh")
    add_test(NAME device.cal.main
      COMMAND ${CMAKE_COMMAND} -E env "CC=${CMAKE_C_COMPILER}" "CFLAGS=${CMAKE_C_FLAGS}"
              sh "${CMAKE_CURRENT_SOURCE_DIR}/run_cal_main_test.sh")
    add_test(NAME device.acquisition
      COMMAND ${CMAKE_COMMAND} -E env "CC=${CMAKE_C_COMPILER}" "CFLAGS=${CMAKE_C_FLAGS}"
              sh "${CMAKE_CURRENT_SOURCE_DIR}/run_device_test.sh" acquisition)
    add_test(NAME device.config
      COMMAND ${CMAKE_COMMAND} -E env "CC=${CMAKE_C_COMPILER}" "CFLAGS=${CMAKE_C_FLAGS}"
              sh "${CMAKE_CURRENT_SOURCE_DIR}/run_device_test.sh" config)
    add_test(NAME device.cal.handler
      COMMAND ${CMAKE_COMMAND} -E env "CC=${CMAKE_C_COMPILER}" "CFLAGS=${CMAKE_C_FLAGS}"
              sh "${CMAKE_CURRENT_SOURCE_DIR}/run_device_test.sh" handler)
    find_package(Threads REQUIRED)
    add_executable(test_cal_local test_cal_local.c ../src/device/cal/local.c)
    target_include_directories(test_cal_local PRIVATE ../src/device ../src/wire)
    target_compile_definitions(test_cal_local PRIVATE _GNU_SOURCE)
    target_link_libraries(test_cal_local PRIVATE Threads::Threads)
    target_link_options(test_cal_local PRIVATE -Wl,--wrap=pthread_cond_clockwait)
    add_test(NAME device.cal.local COMMAND test_cal_local)
    add_executable(test_cal_self_store test_cal_self_store.c ../src/device/cal/self.c
                   ../src/device/cal/self_store.c ../src/device/cal/store_io.c
                   ../src/device/rate.c ../src/wire/dvm_wire.c)
    target_include_directories(test_cal_self_store PRIVATE ../src/device ../src/wire)
    target_compile_definitions(test_cal_self_store PRIVATE LITTLEFS_SUPER_MAGIC=0x0a732923)
    target_link_options(test_cal_self_store PRIVATE
      -Wl,--wrap=statfs,--wrap=open,--wrap=fsync,--wrap=unlink,--wrap=rename,--wrap=read,--wrap=write,--wrap=close)
    add_test(NAME device.cal.self_store COMMAND test_cal_self_store)
    add_executable(test_cal_store test_cal_store.c ../src/device/cal/store.c
                   ../src/device/cal/store_io.c ../src/wire/dvm_wire.c)
    target_include_directories(test_cal_store PRIVATE ../src/device ../src/wire)
    target_compile_definitions(test_cal_store PRIVATE LITTLEFS_SUPER_MAGIC=0x0a732923)
    target_link_options(test_cal_store PRIVATE
      -Wl,--wrap=statfs,--wrap=open,--wrap=fsync,--wrap=unlink,--wrap=rename)
    add_test(NAME device.cal.store COMMAND test_cal_store)
  endif()
endif()
