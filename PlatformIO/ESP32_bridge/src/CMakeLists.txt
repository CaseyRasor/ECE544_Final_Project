# This file was automatically generated for projects
# without default 'CMakeLists.txt' file.

FILE(GLOB_RECURSE app_sources ${CMAKE_SOURCE_DIR}/src/*.*)

# images/images.bin (from scripts/make_esp_images.py) is linked into the
# firmware; main.c reaches it through _binary_images_bin_start/_end.
idf_component_register(SRCS ${app_sources}
                       INCLUDE_DIRS "../images"
                       EMBED_FILES "../images/images.bin")
