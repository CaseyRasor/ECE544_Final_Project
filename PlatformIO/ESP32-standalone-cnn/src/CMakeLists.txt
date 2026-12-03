idf_component_register(
    SRCS "main.cpp" "cnn.cpp" "web.cpp" "network.cpp" "lcd.cpp" "ui.cpp" "model_data.cc"
    INCLUDE_DIRS "." "../include"
    PRIV_REQUIRES esp_wifi esp_netif esp_event nvs_flash esp_http_server esp_timer esp_psram esp_driver_spi esp_driver_gpio
                  espressif__esp-tflite-micro espressif__mdns joltwallet__littlefs
)
