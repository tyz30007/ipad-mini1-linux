cmake_minimum_required(VERSION 3.13)
set(PICO_BOARD pico)
# The owner's Pico has 16 MiB of flash (11.4 MiB store test PASS on hardware,
# 2026-12-04). boards/pico.h assumes 2 MiB, which capped the boot store at
# 1 MiB (store.h: STORE_MAX_TOTAL = flash size - 1 MiB) and made the 5.1 MiB
# fallback store unbootable. Set the real size for the linker flash region and,
# because the board header only defines it #ifndef, as a compile definition for
# every target below (p105_uploader.c static-asserts the resulting cap).
set(PICO_FLASH_SIZE_BYTES 16777216)
include(pico-sdk/pico_sdk_init.cmake)
project(p105_pico_boot C CXX ASM)
set(CMAKE_C_STANDARD 11)
pico_sdk_init()
add_compile_definitions(PICO_FLASH_SIZE_BYTES=16777216)

add_executable(store_test store_test.c sha256.c)
target_compile_options(store_test PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(store_test pico_stdlib pico_bootrom hardware_flash)
pico_enable_stdio_usb(store_test 1)
pico_enable_stdio_uart(store_test 0)

add_executable(p105_uploader p105_uploader.c sha256.c p105_blackbox.c)
# Crashes are logged to the flash black box, then the Pico reboots into Slot 0.
target_compile_definitions(p105_uploader PRIVATE PICO_PANIC_FUNCTION=bb_panic)
target_include_directories(p105_uploader PRIVATE ${CMAKE_CURRENT_LIST_DIR}/uploader_cfg ${CMAKE_CURRENT_LIST_DIR})
target_compile_options(p105_uploader PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(p105_uploader pico_stdlib tinyusb_host tinyusb_board hardware_flash)
pico_enable_stdio_usb(p105_uploader 0)
pico_enable_stdio_uart(p105_uploader 1)

add_executable(p105_uploader_slot1 p105_uploader.c sha256.c p105_blackbox.c)
# Crashes are logged to the flash black box, then the Pico reboots into Slot 0.
target_compile_definitions(p105_uploader_slot1 PRIVATE PICO_PANIC_FUNCTION=bb_panic)
target_include_directories(p105_uploader_slot1 PRIVATE ${CMAKE_CURRENT_LIST_DIR}/uploader_cfg ${CMAKE_CURRENT_LIST_DIR})
target_compile_options(p105_uploader_slot1 PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(p105_uploader_slot1 pico_stdlib tinyusb_host tinyusb_board hardware_flash)
pico_enable_stdio_usb(p105_uploader_slot1 0)
pico_enable_stdio_uart(p105_uploader_slot1 1)
pico_set_linker_script(p105_uploader_slot1 ${CMAKE_CURRENT_LIST_DIR}/memmap_slot1.ld)
