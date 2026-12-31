cmake_minimum_required(VERSION 3.20.0)

# Zephyr doesn't know the Connect Kit, so its description is here, in boards/makerdiary.
list(APPEND BOARD_ROOT ${CMAKE_CURRENT_SOURCE_DIR})

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(ampowl_bridge)

target_sources(app PRIVATE src/main.c src/link.c)
