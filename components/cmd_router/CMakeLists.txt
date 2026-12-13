set(hosted_req "")
if(IDF_TARGET STREQUAL "esp32p4")
    list(APPEND hosted_req espressif__esp_hosted)
endif()

idf_component_register(SRCS "cmd_router.c"
                    INCLUDE_DIRS . "${CMAKE_SOURCE_DIR}/include"
                    REQUIRES console nvs_flash esp_wifi driver spi_flash pcap_capture acl remote_console syslog oled_display mbedtls app_update esp_timer ${hosted_req})
target_compile_options(${COMPONENT_LIB} PRIVATE -Os)
