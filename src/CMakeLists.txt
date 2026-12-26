if(CONFIG_DAQ1000_DVM)
  set(inc ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/device
          ${CMAKE_CURRENT_SOURCE_DIR}/wire)
  if(CONFIG_NSH_LIBRARY)
    list(APPEND inc ${NUTTX_APPS_DIR}/include)
    set(shell_sources device/shell.c device/cal/local.c)
  endif()
  nuttx_add_application(
    NAME dvm_service
    PRIORITY ${CONFIG_DAQ1000_DVM_SERVICE_PRIORITY}
    STACKSIZE ${CONFIG_DAQ1000_DVM_SERVICE_STACKSIZE}
    SRCS
      device/service_main.c
      device/acquisition.c device/adc.c device/cal/calibration.c
      device/cal/external.c device/cal/handler.c
      device/cal/self.c device/cal/self_store.c device/cal/store.c
      device/cal/store_io.c device/cal/tables.c device/cal/voltage.c
      device/config.c device/dac.c device/dvm.c device/frontend.c
      device/link.c device/measurement.c device/rate.c
      device/transport.c wire/dvm_wire.c ${shell_sources}
    INCLUDE_DIRECTORIES ${inc})

  if(CONFIG_NSH_LIBRARY)
    math(EXPR cal_priority "${CONFIG_DAQ1000_DVM_SERVICE_PRIORITY} + 1")
    nuttx_add_application(
      NAME dvmcal
      PRIORITY ${cal_priority}
      STACKSIZE 992
      SRCS device/cal/main.c
      INCLUDE_DIRECTORIES ${inc})
  endif()
endif()
