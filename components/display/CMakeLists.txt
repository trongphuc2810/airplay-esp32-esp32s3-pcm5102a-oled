# Display component — OLED (u8g2) only in this fork.
#
# The upstream ST7789 / LVGL driver and its heavy managed dependencies were
# removed for this ESP32-S3 N16R8 + SSD1306 build: LVGL was being compiled on
# every esp32s3 build even though the OLED profile never links it. Dropping it
# keeps the build lean and avoids extra flash/RAM pressure on an audio device.
# Use the upstream project if you need a TFT/LVGL board profile.

idf_component_register(
    SRCS "display_stub.c"
    INCLUDE_DIRS "include"
)

if(CONFIG_DISPLAY_ENABLED)
    target_sources(${COMPONENT_LIB} PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/display.c")
    target_link_libraries(${COMPONENT_LIB} PRIVATE
        idf::u8g2
        idf::u8g2-hal-esp-idf
        idf::esp_timer)

    target_include_directories(${COMPONENT_LIB} PRIVATE
        "${PROJECT_DIR}/main/rtsp"
        "${PROJECT_DIR}/main/audio"
        "${PROJECT_DIR}/main"
        "${PROJECT_DIR}/components/boards"
        "${PROJECT_DIR}/components/board_utils"
        "${CMAKE_CURRENT_SOURCE_DIR}"
    )
endif()
