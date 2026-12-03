cmake_minimum_required(VERSION 3.16.0)

# CNN backend: TensorFlow Lite Micro + ESP-NN (default, src/cnn.cpp), or
# ESP-DL (-DCNN_BACKEND=espdl, env:esp32s3_espdl, components_espdl/).
set(CNN_BACKEND "tflm" CACHE STRING "tflm or espdl")
if(CNN_BACKEND STREQUAL "espdl")
  list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/components_espdl")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(esp32_standalone_cnn)
