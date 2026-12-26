target_sources(
  board PRIVATE
  stm32_boot.c stm32_bringup.c stm32_spi.c stm32_reset.c
  stm32_userleds.c stm32_adc.c stm32_ad7175.c stm32_ad5121.c
  stm32_pwm.c stm32_progmem.c stm32_ioctl.c)

set_property(GLOBAL PROPERTY LD_SCRIPT "${NUTTX_BOARD_DIR}/scripts/ld.script")

if(CONFIG_ETC_ROMFS)
  nuttx_add_romfs(
    NAME etc MOUNTPOINT etc RCSRCS etc/init.d/rcS
    PATH ${CMAKE_CURRENT_BINARY_DIR}/etc)
  target_link_libraries(board PRIVATE romfs_etc)
endif()
