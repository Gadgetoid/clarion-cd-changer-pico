cmake_minimum_required(VERSION 3.13)

set(NAME clarion-cd-changer-pico)

include(pico_sdk_import.cmake)

project(${NAME} C CXX ASM)
set(CMAKE_C_STANDARD 11)

option(CHANGER_USB_LOG "Print the TinyUSB device log on UART0 (GPIO0 TX, 115200 baud)" OFF)
if(CHANGER_USB_LOG)
    set(LOG 2)
endif()

pico_sdk_init()

set(TEST_AUDIO ${CMAKE_CURRENT_LIST_DIR}/audio/hello.raw CACHE FILEPATH "16-bit little-endian mono 44.1 kHz audio played as track 1")
configure_file(src/test_audio.S.in ${CMAKE_CURRENT_BINARY_DIR}/test_audio.S @ONLY)
set_property(SOURCE ${CMAKE_CURRENT_BINARY_DIR}/test_audio.S APPEND PROPERTY OBJECT_DEPENDS ${TEST_AUDIO})

add_executable(${NAME}
    src/main.c
    src/changer.c
    src/diagnostics.c
    src/usb_descriptors.c
    ${CMAKE_CURRENT_BINARY_DIR}/test_audio.S
)

target_include_directories(${NAME} PRIVATE src)
target_compile_options(${NAME} PRIVATE -Wall -Wextra)
target_link_libraries(${NAME} PRIVATE pico_stdlib tinyusb_device)
if(PICO_CYW43_SUPPORTED)
    target_link_libraries(${NAME} PRIVATE pico_cyw43_arch_none)
endif()
if(PICO_PLATFORM STREQUAL "rp2040")
    target_compile_definitions(${NAME} PRIVATE TUD_OPT_RP2040_USB_DEVICE_ENUMERATION_FIX=1)
endif()

if(CHANGER_USB_LOG)
    pico_enable_stdio_uart(${NAME} 1)
    pico_enable_stdio_usb(${NAME} 0)
endif()

pico_add_extra_outputs(${NAME})
