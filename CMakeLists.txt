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

find_package(Python3 REQUIRED COMPONENTS Interpreter)

set(CHANGER_DISCS
    "1:audio/disc1-track1.raw,audio/disc1-track2.raw"
    "2:audio/disc2.raw"
    "4:audio/disc4.raw"
    "5:data:audio/disc5.mp3"
    CACHE STRING "Discs, one per slot: SLOT:TRACK[,TRACK...] for an audio disc, tracks 16-bit little-endian mono 44.1 kHz raw files, or SLOT:data:FILE[,FILE...] for a data disc holding those files; slots 1-6")

set(DISCS_ASM "")
set(DISCS_TRACKS "")
set(DISCS_SLOTS "")
set(DISCS_DEPENDS "")
set(DISCS_DECLARATIONS "")
set(track_index 0)
foreach(disc IN LISTS CHANGER_DISCS)
    string(REPLACE ":" ";" disc_fields "${disc}")
    list(LENGTH disc_fields field_count)
    list(GET disc_fields 0 slot)
    if(slot LESS 1 OR slot GREATER 6)
        message(FATAL_ERROR "CHANGER_DISCS: slot ${slot} isn't 1-6")
    endif()
    set(data 0)
    if(field_count EQUAL 3)
        list(GET disc_fields 1 kind)
        if(NOT kind STREQUAL "data")
            message(FATAL_ERROR "CHANGER_DISCS: slot ${slot} has kind ${kind}, only data is known")
        endif()
        list(GET disc_fields 2 files)
        string(REPLACE "," ";" files "${files}")
        set(file_paths "")
        foreach(file IN LISTS files)
            get_filename_component(file_path "${file}" ABSOLUTE BASE_DIR ${CMAKE_CURRENT_LIST_DIR})
            list(APPEND file_paths "${file_path}")
        endforeach()
        set(image ${CMAKE_CURRENT_BINARY_DIR}/disc${slot}.iso)
        add_custom_command(OUTPUT ${image}
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/tools/mkiso.py ${image} DISC${slot} ${file_paths}
            DEPENDS ${file_paths} ${CMAKE_CURRENT_LIST_DIR}/tools/mkiso.py
            VERBATIM)
        set(tracks ${image})
        set(data 1)
    else()
        list(GET disc_fields 1 tracks)
        string(REPLACE "," ";" tracks "${tracks}")
    endif()
    list(LENGTH tracks track_count)
    if(track_count GREATER 8)
        message(FATAL_ERROR "CHANGER_DISCS: slot ${slot} has ${track_count} tracks, at most 8")
    endif()
    math(EXPR slot_index "${slot} - 1")
    string(APPEND DISCS_SLOTS "    [${slot_index}] = { ${track_index}, ${track_count}, ${data} },\n")
    foreach(track IN LISTS tracks)
        get_filename_component(track_path "${track}" ABSOLUTE BASE_DIR ${CMAKE_CURRENT_LIST_DIR})
        string(APPEND DISCS_ASM "    .balign 4\ntrack_${track_index}:\n    .incbin \"${track_path}\"\ntrack_${track_index}_end:\n    .global track_${track_index}\n    .global track_${track_index}_end\n")
        string(APPEND DISCS_DECLARATIONS "extern const int16_t track_${track_index}[];\nextern const uint8_t track_${track_index}_end[];\n")
        string(APPEND DISCS_TRACKS "    { track_${track_index}, track_${track_index}_end },\n")
        list(APPEND DISCS_DEPENDS "${track_path}")
        math(EXPR track_index "${track_index} + 1")
    endforeach()
endforeach()
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/discs.S "    .section .rodata.discs, \"a\"\n${DISCS_ASM}")
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/discs.c "#include \"discs.h\"\n\n${DISCS_DECLARATIONS}\nconst struct changer_track changer_tracks[] = {\n${DISCS_TRACKS}};\n\nconst struct changer_disc changer_discs[CHANGER_SLOTS] = {\n${DISCS_SLOTS}};\n")
set_property(SOURCE ${CMAKE_CURRENT_BINARY_DIR}/discs.S APPEND PROPERTY OBJECT_DEPENDS "${DISCS_DEPENDS}")

add_executable(${NAME}
    src/main.c
    src/changer.c
    src/diagnostics.c
    src/usb_descriptors.c
    ${CMAKE_CURRENT_BINARY_DIR}/discs.S
    ${CMAKE_CURRENT_BINARY_DIR}/discs.c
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
