# CNN backend (project CMakeLists.txt): TensorFlow Lite Micro + ESP-NN here,
# or ESP-DL in components_espdl/cnn_espdl (env:esp32s3_espdl).
set(app_srcs "main.cpp" "downscale.cpp" "web.cpp" "network.cpp" "lcd.cpp" "ui.cpp" "test_link.cpp")
set(backend_requires espressif__esp-tflite-micro espressif__esp-nn)
if(CNN_BACKEND STREQUAL "espdl")
  set(backend_requires cnn_espdl)
else()
  list(APPEND app_srcs "cnn.cpp" "dw_conv.cpp" "arena_planner.cpp" "model_data.cc")
endif()

idf_component_register(
    SRCS ${app_srcs}
    INCLUDE_DIRS "." "../include"
    PRIV_REQUIRES esp_wifi esp_netif esp_event nvs_flash esp_http_server esp_timer esp_psram esp_driver_spi esp_driver_gpio
                  esp_driver_usb_serial_jtag esp_rom
                  ${backend_requires} espressif__mdns joltwallet__littlefs
)
