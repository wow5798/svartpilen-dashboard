idf_component_register(
    SRCS
        "main.c"
        "can_bus.c"
        "can_decoder.c"
        "can_diag.c"
        "ble_time.c"
        "ble_hid.c"
        "ble_shot.c"
        "ble_ams.c"
        "ble_ancs.c"
        "ble_gopro.c"
        "boot_summary.c"
        "di_button.c"
        "fuel_gauge.c"
        "fw_update.c"
        "history_view.c"
        "imu_lean.c"
        "lean_view.c"
        "lv_mem_psram.c"
        "ride_history.c"
        "sd_card.c"
        "settings_view.c"
        "sys_diag.c"
        "trip_odometer.c"
        "font_dinish_bold_28.c"
        "font_dinish_bold_88.c"
        "font_dinish_bold_96.c"
        "font_dinish_bold_112.c"
        "font_jp_title_28.c"
        "font_jp_weekday_16.c"
        "font_dinish_semibold_14.c"
        "font_dinish_semibold_16.c"
        "font_dinish_semibold_20.c"
        "font_dinish_semibold_28.c"
        "font_dinish_semibold_40.c"
        "../components/waveshare_rgb_lcd_port.c"
    INCLUDE_DIRS
        "."
        "../components"
    REQUIRES esp_driver_twai esp_driver_i2c esp_driver_spi esp_driver_sdspi sdmmc fatfs espressif__esp_new_jpeg
             esp_app_format app_update esp_timer bt nvs_flash espcoredump)

idf_build_get_property(build_components BUILD_COMPONENTS)
if("lvgl" IN_LIST build_components)
    idf_component_get_property(lvgl_lib lvgl COMPONENT_LIB)
elseif("lvgl__lvgl" IN_LIST build_components)
    idf_component_get_property(lvgl_lib lvgl__lvgl COMPONENT_LIB)
endif()

if(lvgl_lib)
    target_compile_options(${lvgl_lib} PRIVATE -Wno-format)
endif()

# LVGL calls lv_malloc_core() & co. from lv_mem_psram.c; force the linker
# to pull that object from this archive before liblvgl is scanned.
target_link_libraries(${COMPONENT_LIB} INTERFACE "-u lv_malloc_core")
