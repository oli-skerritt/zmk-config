if(CONFIG_BATTERY_LOW_LED OR CONFIG_REPORT_COMMON OR CONFIG_SPLIT_RECONNECT OR
   CONFIG_WAKE_REPORT OR
   (CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING AND NOT CONFIG_ZMK_BATTERY_REPORTING))
  zephyr_library()
  # ZMK's own headers (event manager, behaviors, battery/activity events)
  zephyr_library_include_directories(${CMAKE_SOURCE_DIR}/include)
  zephyr_library_sources_ifdef(CONFIG_BATTERY_LOW_LED src/battery_low_led.c)
  zephyr_library_sources_ifdef(CONFIG_SPLIT_RECONNECT src/split_reconnect.c)
  zephyr_library_sources_ifdef(CONFIG_WAKE_REPORT src/wake_report.c)
  zephyr_library_sources_ifdef(CONFIG_REPORT_COMMON src/report_common.c)
  zephyr_library_sources_ifdef(CONFIG_BATTERY_REPORT_KEY src/behavior_battery_report.c)
  zephyr_library_sources_ifdef(CONFIG_LINK_REPORT_KEY src/behavior_link_report.c)
  zephyr_library_sources_ifdef(CONFIG_STATUS_SERIAL src/status_serial.c)

  # ZMK v0.3 only builds the battery event definitions when the device has a
  # battery of its own, but a battery-less central (the dongle) that fetches
  # peripheral levels still raises them. Build them here in that case.
  if(CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING AND NOT CONFIG_ZMK_BATTERY_REPORTING)
    zephyr_library_sources(${CMAKE_SOURCE_DIR}/src/events/battery_state_changed.c)
  endif()
endif()
