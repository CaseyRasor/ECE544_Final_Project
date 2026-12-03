# ESP-DL backend for cnn.h (env:esp32s3_espdl). The model comes from
# scripts/espdl_convert.py; cnn.h, the input LUT and the reference images
# are shared with the TFLM backend in src/.
idf_component_register(
    SRCS "cnn_espdl.cpp"
    PRIV_INCLUDE_DIRS "${CMAKE_SOURCE_DIR}/src"
    PRIV_REQUIRES espressif__esp-dl esp_timer
    EMBED_FILES "${CMAKE_SOURCE_DIR}/espdl/model.espdl"
)
