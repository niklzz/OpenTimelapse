set(drv ${CMAKE_CURRENT_LIST_DIR}/../../../drivers)
idf_component_register(SRCS main.cpp ${drv}/ptpip/ptpip.cpp ${drv}/sony/sony.cpp
                       INCLUDE_DIRS ${drv} ${drv}/../core
                       EMBED_TXTFILES index.html ${drv}/../profiles/timelapse.json ${drv}/../profiles/tz.json
                       PRIV_REQUIRES esp_wifi esp_netif esp_event esp_http_server nvs_flash esp_driver_usb_serial_jtag esp_timer)

# Pairing identity, same file as the host CLI: the camera remembers one GUID, so the box must reuse it.
if(DEFINED ENV{LAPSE_GUID_FILE})
    set(guid_file $ENV{LAPSE_GUID_FILE})
else()
    set(guid_file ${CMAKE_CURRENT_LIST_DIR}/../../../v01_out/ptpip_guid.txt)
endif()
file(READ ${guid_file} guid)
string(STRIP "${guid}" guid)
string(LENGTH "${guid}" guid_len)
if(NOT guid MATCHES "^[0-9a-fA-F]+$" OR NOT guid_len EQUAL 32)
    message(FATAL_ERROR "${guid_file}: need 32 hex chars (pairing GUID)")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${guid_file})
target_compile_definitions(${COMPONENT_LIB} PRIVATE LAPSE_GUID="${guid}"
    PTPIP_MAX_DATA=768*1024)  # 2 MB PSRAM: the frame being received + the last one kept for the page
