cmake_minimum_required(VERSION 3.5)

set(PROJECT_VER "1.0.1")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# Build only the components main (and its dependencies) needs. Wi-Fi is
# not used; this also leaves out wifi_provisioning, http, mqtt and so on.
idf_build_set_property(MINIMAL_BUILD ON)

# Two BLE links pair / encrypt independently (iPhone and GoPro, see
# main/ble_gopro.c); NimBLE's default allows one security procedure at a
# time, and the iPhone's can stay pending for 30 s. Not in Kconfig.
idf_build_set_property(COMPILE_DEFINITIONS "MYNEWT_VAL_BLE_SM_MAX_PROCS=2" APPEND)

project(lvgl_v9_demo)
