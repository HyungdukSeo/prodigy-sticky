FILE(GLOB_RECURSE raw_app_sources ${CMAKE_SOURCE_DIR}/src/*.c ${CMAKE_SOURCE_DIR}/src/*.cpp)
set(app_sources "")
foreach(f ${raw_app_sources})
    get_filename_component(fname "${f}" NAME)
    if(NOT fname MATCHES "^\\._")
        list(APPEND app_sources "${f}")
    endif()
endforeach()

idf_component_register(
    SRCS ${app_sources}
    INCLUDE_DIRS "."
    REQUIRES microlink libssh2_esp32 app_update esp_http_client esp-tls mbedtls nvs_flash bt esp_wifi lwip json arduino_tinyusb
)
