# Wrapper component exporting the prebuilt TinyUSB library from framework-arduinoespressif32-libs
set(_libs_root "")
if(EXISTS "$ENV{HOME}/.platformio/packages/framework-arduinoespressif32-libs/${IDF_TARGET}/lib/libarduino_tinyusb.a")
    set(_libs_root "$ENV{HOME}/.platformio/packages/framework-arduinoespressif32-libs/${IDF_TARGET}")
endif()

# Also check relative to the arduino component directory (works for custom PLATFORMIO_CORE_DIR)
if(NOT _libs_root)
    foreach(_cdir ${COMPONENT_DIRS})
        if(_cdir MATCHES "framework-arduinoespressif32$")
            get_filename_component(_pkg_parent "${_cdir}" DIRECTORY)
            if(EXISTS "${_pkg_parent}/framework-arduinoespressif32-libs/${IDF_TARGET}/lib/libarduino_tinyusb.a")
                set(_libs_root "${_pkg_parent}/framework-arduinoespressif32-libs/${IDF_TARGET}")
            endif()
        endif()
    endforeach()
endif()

if(NOT _libs_root)
    message(FATAL_ERROR "arduino_tinyusb: cannot locate framework-arduinoespressif32-libs/${IDF_TARGET}/lib/libarduino_tinyusb.a")
endif()

idf_component_register(
    INCLUDE_DIRS
        "${_libs_root}/include/arduino_tinyusb/include"
        "${_libs_root}/include/arduino_tinyusb/tinyusb/src"
    REQUIRES usb
)

add_prebuilt_library(arduino_tinyusb_prebuilt "${_libs_root}/lib/libarduino_tinyusb.a"
    REQUIRES usb freertos esp_hw_support driver
)
target_link_libraries(${COMPONENT_LIB} INTERFACE arduino_tinyusb_prebuilt)
