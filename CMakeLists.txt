cmake_minimum_required(VERSION 3.5)

set(PROJECT_VER "1.0.1")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# Build only the components main (and its dependencies) needs. Wi-Fi is
# not used; this also leaves out wifi_provisioning, http, mqtt and so on.
idf_build_set_property(MINIMAL_BUILD ON)

project(lvgl_v9_demo)
