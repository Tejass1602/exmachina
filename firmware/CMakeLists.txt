cmake_minimum_required(VERSION 3.20.0)

# Enable TFLite Micro via Zephyr's extra modules mechanism
list(APPEND ZEPHYR_EXTRA_MODULES "/home/tejas/zephyrproject/zephyr/modules/tflite-micro")

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(exmachina_probe)

# Board target: Raspberry Pi Pico 2 W (RP2350A)
# Use the rpi_pico2 board definition with rp2350a/m33/w variant
set(BOARD_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/boards)
target_include_directories(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../shared)

# Source files
target_sources(app PRIVATE
    src/main.c
    src/kws.cpp
    src/kws_model_data.c
)

# Link with shared protocol header
zephyr_include_directories(../shared)

# Disable thread-safe statics for C++ (Zephyr doesn't support C++ ABI for this)
set(NO_THREADSAFE_STATICS $<TARGET_PROPERTY:compiler-cpp,no_threadsafe_statics>)
zephyr_compile_options($<$<COMPILE_LANGUAGE:CXX>:${NO_THREADSAFE_STATICS}>)