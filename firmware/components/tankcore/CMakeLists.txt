# Platform-agnostic reflex layer + renderer + progression, shared verbatim with
# sim/ via ../../../common, plus this platform's implementation of the
# progression ports (NVS + wall clock). The ports live here, not in main, so
# the static-archive link order resolves (tankcore -> nvs_flash).
set(COMMON ${CMAKE_CURRENT_LIST_DIR}/../../../common)
idf_component_register(
    SRCS "${COMMON}/tank.c" "${COMMON}/advisor.c" "${COMMON}/render.c" "${COMMON}/backgrounds.c" "${COMMON}/icons.c" "${COMMON}/icons4.c" "${COMMON}/progression.c" "${COMMON}/setup.c"
         "${COMMON}/audio.c" "${COMMON}/notice.c" "${COMMON}/sounds.c" "${COMMON}/battery.c" "${COMMON}/update.c" "${COMMON}/wifi_nets.c" "${COMMON}/advanced.c" "${COMMON}/shelf.c" "${COMMON}/boot_show.c" "${COMMON}/passport.c" "${COMMON}/link.c" "${COMMON}/tank_link.c" "${COMMON}/collection.c" "${COMMON}/gift.c" "${COMMON}/sdgift.c" "${COMMON}/swap.c" "${COMMON}/jelly.c" "${COMMON}/octo.c" "${COMMON}/octopus.c" "${COMMON}/school.c" "${COMMON}/piranha_spike.c" "${COMMON}/lib_thumbs.c" "${COMMON}/lib_pics.c" "${COMMON}/xt_notice.c"
         "persist_port_esp.c" "rtc_port_pcf85063.c"
    INCLUDE_DIRS "${COMMON}" "."
    PRIV_REQUIRES nvs_flash esp_driver_i2c esp_partition
)
# POP_CAP (the keeper's 5-fish cap) is common/tank.h's, the same for the sim and every board: never defined here
# (tank.h stops a build that does). N_FISH_MAX stays 6, the array bound.
target_compile_options(${COMPONENT_LIB} PRIVATE -O2 -ffast-math)
# the frame's fine split on the glass (measurement builds only: `PT_PERF=1 idf.py ...`; never a release build)
if(DEFINED ENV{PT_PERF})
    target_compile_definitions(${COMPONENT_LIB} PUBLIC PT_PERF)
endif()
# THE APP'S ROOM (0.4.2): the code that never draws a pixel or runs the model - the save, the shelf's books, the tank
# link and its gifts, the passport's data, ADVANCED - is compiled for size (~25 KB of the app slot); the renderer, the
# reflexes and the setup page keep -O2 (a frame never waits on these). Source options come after the target's -O2.
set_source_files_properties("${COMMON}/progression.c" "${COMMON}/advanced.c" "${COMMON}/shelf.c" "${COMMON}/passport.c"
    "${COMMON}/link.c" "${COMMON}/tank_link.c" "${COMMON}/collection.c" "${COMMON}/gift.c" "${COMMON}/sdgift.c" "${COMMON}/swap.c"
    PROPERTIES COMPILE_OPTIONS "-Os")
# THE CROWPANEL P4's ROOM (its SD CARD page, sd_backup.c: FAT and SDMMC took ~50 KB the slot did not have): on that board
# only, the first-run setup flow, the updates page, the Wi-Fi list, the boot show and the notices are compiled for size
# too - pages, not the tank's frame, and the P4 at 360 MHz has the time to spare. The pocket boards keep -O2 there.
if(CONFIG_POCKET_TANK_CROWP4)
    set_source_files_properties("${COMMON}/setup.c" "${COMMON}/update.c" "${COMMON}/wifi_nets.c" "${COMMON}/boot_show.c" "${COMMON}/notice.c"
        PROPERTIES COMPILE_OPTIONS "-Os;-Wno-format-truncation")   # (-Os reads update.c's snprintf bounds more warily: no new truncation, the same buffers)
endif()
# the world's shape is compiled in (common/tank.h): the bowl for the round board.
# PUBLIC: every component that sees tank.h must see the same world.
if(CONFIG_POCKET_TANK_ROUND)
    target_compile_definitions(${COMPONENT_LIB} PUBLIC TANK_ROUND)
endif()
# the frame in the panel's byte order on the SPI boards (2026-10-23, render.h PT_FB_SWAP): the SPI DMA
# sends it straight from PSRAM on the flush task; the sim builds without it (its pixel tests). NOT on the
# FNK0115 / CrowPanel P4 (POCKET_TANK_PANEL_FBS): their RGB / MIPI-DSI controllers scan the frame buffers
# in the CPU's own byte order - swapped there, every colour came out wrong and the dither turned to speckle.
# Nor on the big screens (POCKET_TANK_P4): the PPA turns a frame in the chip's own byte order
if(NOT CONFIG_POCKET_TANK_PANEL_FBS AND NOT CONFIG_POCKET_TANK_P4)
    target_compile_definitions(${COMPONENT_LIB} PUBLIC PT_FB_SWAP=1)
endif()
if(CONFIG_POCKET_TANK_WATCH)   # the watch's 410 x 502 portrait tank
    target_compile_definitions(${COMPONENT_LIB} PUBLIC TANK_WATCH)
endif()
if(CONFIG_POCKET_TANK_SQUARE)  # the square's 480 x 480 tank
    target_compile_definitions(${COMPONENT_LIB} PUBLIC TANK_SQUARE)
endif()
if(CONFIG_POCKET_TANK_FNK0115) # the Freenove FNK0115's 800 x 480 tank
    target_compile_definitions(${COMPONENT_LIB} PUBLIC TANK_WIDE)
endif()
if(CONFIG_POCKET_TANK_CROWP4)   # the Elecrow CrowPanel P4's 1024 x 600 tank
    target_compile_definitions(${COMPONENT_LIB} PUBLIC TANK_WIDE TANK_WIDE_1024)
endif()
if(CONFIG_POCKET_TANK_P4)      # the P4 home tank's 640 x 400 world
    target_compile_definitions(${COMPONENT_LIB} PUBLIC TANK_P4)
endif()
if(CONFIG_POCKET_TANK_TAB5)    # the small home tank (M5Stack Tab5): the same world, 720 tall - and its own hardware (TANK_TAB5_HW: the
    target_compile_definitions(${COMPONENT_LIB} PUBLIC TANK_TAB5 TANK_TAB5_HW)   # firmware's ports; TANK_TAB5 alone is the 720-tall world)
endif()
if(CONFIG_POCKET_TANK_P4_LCD7) # BETA (2026-11-22): the Waveshare 7 inch - the Tab5's 720-tall world on Waveshare's board (docs/board-p4-7-8-beta.md)
    target_compile_definitions(${COMPONENT_LIB} PUBLIC TANK_TAB5 TANK_P4_LCD7 TANK_P4_BETA)
endif()
if(CONFIG_POCKET_TANK_P4_LCD8) # BETA (2026-11-22): the Waveshare 8 inch - the 10.1's world and board, its own panel table
    target_compile_definitions(${COMPONENT_LIB} PUBLIC TANK_P4_LCD8 TANK_P4_BETA)
endif()
