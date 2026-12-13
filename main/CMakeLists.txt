# Re-apply esp_hosted robustness fixes to the managed component (it is
# re-downloaded by the component manager, so the fixes cannot live there).
execute_process(
    COMMAND python3 ${CMAKE_CURRENT_LIST_DIR}/../tools/patch_hosted.py
    RESULT_VARIABLE PATCH_HOSTED_RC)

set(main_priv_requires
    pcap_capture esp_wifi esp_netif console nvs_flash driver esp_http_server
    fatfs cmd_router dhcpserver wpa_supplicant cmd_system acl remote_console
    syslog oled_display json esp_wireguard esp_eth http_server mqtt_ha app_update
    esp_driver_i2c mbedtls)

# ESP32-C5 uses a bit-bang WS2812 driver; all other targets use the RMT-backed
# espressif/led_strip managed component.
if(NOT IDF_TARGET STREQUAL "esp32c5")
    list(APPEND main_priv_requires led_strip)
endif()

list(APPEND main_priv_requires espressif__mdns)

if(IDF_TARGET STREQUAL "esp32p4")
    list(APPEND main_priv_requires tab5_bsp esp_lvgl_port esp_video quirc esp_driver_ppa zxing sensor_bmi270)
endif()

idf_component_register(SRCS "esp32_nat_router.c"
                            "portmap.c"
                            "dhcp_manager.c"
                            "vpn_manager.c"
                            "netif_hooks.c"
                            "led_strip_status.c"
                            "tab5_power.c"
                            "tab5_beep.c"
                            "tab5_diag.c"
                            "tab5_ui.c"
                            "tab5_qr.c"
                            "tab5_zxing.cpp"
                    INCLUDE_DIRS "."
                    PRIV_REQUIRES ${main_priv_requires})
target_compile_options(__idf_main PRIVATE -O2)
# Setup and event-handling files build for size; netif_hooks.c stays on -O2
# because it sits on the packet path. Source-level COMPILE_OPTIONS are emitted
# after the target options, so the later -Os wins for the listed files.
set_source_files_properties(esp32_nat_router.c portmap.c dhcp_manager.c vpn_manager.c led_strip_status.c
    PROPERTIES COMPILE_OPTIONS "-Os")
