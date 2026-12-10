# == DO NOT EDIT THE FOLLOWING LINES for the Raspberry Pi Pico VS Code Extension to work ==
if(WIN32)
    set(USERHOME $ENV{USERPROFILE})
else()
    set(USERHOME $ENV{HOME})
endif()
set(sdkVersion 2.2.0)
set(toolchainVersion 14_2_Rel1)
set(picotoolVersion 2.2.0-a4)
set(picoVscode ${USERHOME}/.pico-sdk/cmake/pico-vscode.cmake)
if (EXISTS ${picoVscode})
    include(${picoVscode})
endif()
# ====================================================================================
cmake_minimum_required(VERSION 3.13)

# Set board type for Pico W (must be set before including SDK)
set(PICO_BOARD pico2_w CACHE STRING "Board type")

# Set PICO_SDK_PATH if not already set
if(NOT DEFINED ENV{PICO_SDK_PATH})
    set(ENV{PICO_SDK_PATH} "/Users/fran150/.pico-sdk/sdk/2.2.0")
endif()

# Include the Pico SDK
include($ENV{PICO_SDK_PATH}/external/pico_sdk_import.cmake)

# Set project name and languages
project(mia C CXX ASM)

# Set C standard
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

# Initialize the Pico SDK
pico_sdk_init()

# Generate kernel data from kernel.bin at build time
set(KERNEL_BIN_FILE "${CMAKE_SOURCE_DIR}/kernel.bin")
set(KERNEL_DATA_FILE "${CMAKE_BINARY_DIR}/generated/kernel_data.c")
set(TINYUSB_FATFS_SOURCE "$ENV{PICO_SDK_PATH}/lib/tinyusb/lib/fatfs/source")

# Create the generated directory
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/generated")

# Custom command to generate kernel_data.c from kernel.bin
add_custom_command(
    OUTPUT ${KERNEL_DATA_FILE}
    COMMAND ${CMAKE_COMMAND}
        -DKERNEL_BIN_FILE=${KERNEL_BIN_FILE}
        -DKERNEL_DATA_FILE=${KERNEL_DATA_FILE}
        -P ${CMAKE_SOURCE_DIR}/scripts/generate_kernel_data.cmake
    DEPENDS ${KERNEL_BIN_FILE} ${CMAKE_SOURCE_DIR}/scripts/generate_kernel_data.cmake
    COMMENT "Generating kernel data from kernel.bin"
    VERBATIM
)

# Select the character set to embed (one of the files in charsets/<name>.bin).
# Override with: cmake -DMIA_CHARSET=openroms ..
# clascii is the Clementina charset (Phase 5): a flat 8-bank CHR dump that
# video_load_default_font loads flat; openroms remains a plane-0-blocks fallback.
set(MIA_CHARSET "clascii" CACHE STRING "Character set embedded into the firmware")
set(CHARSET_BIN_FILE "${CMAKE_SOURCE_DIR}/charsets/${MIA_CHARSET}.bin")
set(CHARSET_DATA_FILE "${CMAKE_BINARY_DIR}/generated/charset_data.c")

# Custom command to generate charset_data.c from the selected charsets/<name>.bin
add_custom_command(
    OUTPUT ${CHARSET_DATA_FILE}
    COMMAND ${CMAKE_COMMAND}
        -DCHARSET_BIN_FILE=${CHARSET_BIN_FILE}
        -DCHARSET_DATA_FILE=${CHARSET_DATA_FILE}
        -P ${CMAKE_SOURCE_DIR}/scripts/generate_charset_data.cmake
    DEPENDS ${CHARSET_BIN_FILE} ${CMAKE_SOURCE_DIR}/scripts/generate_charset_data.cmake
    COMMENT "Generating charset data from ${MIA_CHARSET}.bin"
    VERBATIM
)

# Select the default video palette to embed (one of palettes/<name>.palette.bin).
# Override with: cmake -DMIA_PALETTE=other-palette ..
set(MIA_PALETTE "clementina-text" CACHE STRING "Default video palette embedded into the firmware")
set(PALETTE_BIN_FILE "${CMAKE_SOURCE_DIR}/palettes/${MIA_PALETTE}.palette.bin")
set(PALETTE_DATA_FILE "${CMAKE_BINARY_DIR}/generated/palette_data.c")

# Custom command to generate palette_data.c from the selected palette file.
add_custom_command(
    OUTPUT ${PALETTE_DATA_FILE}
    COMMAND ${CMAKE_COMMAND}
        -DPALETTE_BIN_FILE=${PALETTE_BIN_FILE}
        -DPALETTE_DATA_FILE=${PALETTE_DATA_FILE}
        -P ${CMAKE_SOURCE_DIR}/scripts/generate_palette_data.cmake
    DEPENDS ${PALETTE_BIN_FILE} ${CMAKE_SOURCE_DIR}/scripts/generate_palette_data.cmake
    COMMENT "Generating palette data from ${MIA_PALETTE}.palette.bin"
    VERBATIM
)

# The firmware's version: the release tag in MIA_VERSION (the release workflow
# sets it), else "dev", with the commit it is built from. The script runs on
# every build, so the commit is always the current one.
set(VERSION_DATA_FILE "${CMAKE_BINARY_DIR}/generated/version_data.c")
add_custom_target(mia_version
    COMMAND ${CMAKE_COMMAND}
        -DMIA_VERSION=$ENV{MIA_VERSION}
        -DSOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DVERSION_DATA_FILE=${VERSION_DATA_FILE}
        -P ${CMAKE_SOURCE_DIR}/scripts/generate_version_data.cmake
    BYPRODUCTS ${VERSION_DATA_FILE}
    COMMENT "Recording the firmware version"
    VERBATIM
)

# Add executable
add_executable(mia
    src/mia/main.c
    src/mia/audio/audio.c
    src/mia/etc/err.c
    src/mia/cmds/cmds.c
    src/mia/mem/dma.c
    src/mia/mem/indexes.c
    src/mia/mem/mem.c
    src/mia/mem/regs.c
    src/mia/con/con.c
    src/mia/con/con_cmds.c
    src/mia/con/con_diag.c
    src/mia/con/con_keys.c
    src/mia/con/monitor.c
    src/mia/input/input.c
    src/mia/input/input_state.c
    src/mia/input/input_text.c
    src/mia/input/input_wifi.c
    src/mia/net/wifi.c
    src/mia/net/wifi_config.c
    src/mia/sd/sd.c
    src/mia/sd/sd_diskio.c
    src/mia/sys/exec.c
    src/mia/sys/led.c
    src/mia/sys/mia.c
    src/mia/sys/reset.c
    src/mia/sys/timing.c
    src/mia/sys/speed.c
    src/mia/sys/sysmon.c
    src/mia/video/video.c
    ${KERNEL_DATA_FILE}   # Add generated kernel data
    ${CHARSET_DATA_FILE}  # Add generated charset data
    ${PALETTE_DATA_FILE}  # Add generated palette data
    ${VERSION_DATA_FILE}  # Add generated firmware version
)
add_dependencies(mia mia_version)

# Generate PIO headers
pico_generate_pio_header(mia ${CMAKE_SOURCE_DIR}/src/mia/sys/sys.pio)

# Add include directories
target_include_directories(mia PRIVATE
    src/
    src/mia
    src/mia/audio
    src/mia/etc
    src/mia/cmds
    src/mia/con
    src/mia/hardware
    src/mia/input
    src/mia/irq
    src/mia/mem
    src/mia/net
    src/mia/rom
    src/mia/sd
    src/mia/sys
    src/mia/video
    ${CMAKE_BINARY_DIR}/generated  # Include generated files directory
    ${TINYUSB_FATFS_SOURCE}
)

target_sources(mia PRIVATE
    ${TINYUSB_FATFS_SOURCE}/ff.c
    ${TINYUSB_FATFS_SOURCE}/ffunicode.c
)

# Link libraries
target_link_libraries(mia
    pico_stdlib
    pico_multicore
    pico_bootrom
    hardware_adc
    hardware_gpio
    hardware_pwm
    hardware_clocks
    hardware_pio
    hardware_dma
    hardware_spi
    pico_cyw43_arch_lwip_poll
    m
)

# The terminal console runs over USB stdio; UART output is off.
pico_enable_stdio_usb(mia 1)
pico_enable_stdio_uart(mia 0)

# Create map/bin/hex/uf2 files
pico_add_extra_outputs(mia)

# Compiler flags for optimization and debugging
target_compile_options(mia PRIVATE
    -Wall
    -Wextra
)

# Define preprocessor macros
target_compile_definitions(mia PRIVATE
    PICO_DEFAULT_UART=0
    PICO_DEFAULT_UART_TX_PIN=0
    PICO_DEFAULT_UART_RX_PIN=1
    CYW43_PIO_CLOCK_DIV_DYNAMIC=1
    CYW43_HOST_NAME="MIA-Clementina"
)

if(DEFINED ENV{MIA_WIFI_SSID})
    target_compile_definitions(mia PRIVATE MIA_WIFI_SSID="$ENV{MIA_WIFI_SSID}")
endif()

if(DEFINED ENV{MIA_WIFI_PASSWORD})
    target_compile_definitions(mia PRIVATE MIA_WIFI_PASSWORD="$ENV{MIA_WIFI_PASSWORD}")
endif()

# MIA_WIFI_MODE: sta (default when SSID is set), ap, or off.
# Translated to an integer constant so C can compare it without string macros.
if(DEFINED ENV{MIA_WIFI_MODE})
    string(TOLOWER "$ENV{MIA_WIFI_MODE}" _wifi_mode)
    if(_wifi_mode STREQUAL "ap")
        target_compile_definitions(mia PRIVATE MIA_WIFI_DEFAULT_MODE=2)
    elseif(_wifi_mode STREQUAL "off")
        target_compile_definitions(mia PRIVATE MIA_WIFI_DEFAULT_MODE=0)
    else()
        target_compile_definitions(mia PRIVATE MIA_WIFI_DEFAULT_MODE=1)
    endif()
elseif(DEFINED ENV{MIA_WIFI_SSID})
    target_compile_definitions(mia PRIVATE MIA_WIFI_DEFAULT_MODE=1)
else()
    target_compile_definitions(mia PRIVATE MIA_WIFI_DEFAULT_MODE=0)
endif()

if(DEFINED ENV{MIA_VIDEO_UDP_PORT})
    target_compile_definitions(mia PRIVATE MIA_VIDEO_UDP_PORT=$ENV{MIA_VIDEO_UDP_PORT})
endif()

if(DEFINED ENV{MIA_INPUT_UDP_PORT})
    target_compile_definitions(mia PRIVATE MIA_INPUT_UDP_PORT=$ENV{MIA_INPUT_UDP_PORT})
endif()

if(DEFINED ENV{MIA_AUDIO_L_PIN})
    target_compile_definitions(mia PRIVATE MIA_AUDIO_L_PIN=$ENV{MIA_AUDIO_L_PIN})
endif()

if(DEFINED ENV{MIA_AUDIO_R_PIN})
    target_compile_definitions(mia PRIVATE MIA_AUDIO_R_PIN=$ENV{MIA_AUDIO_R_PIN})
endif()

if(DEFINED ENV{MIA_AUDIO_IRQ_PIN})
    target_compile_definitions(mia PRIVATE MIA_AUDIO_IRQ_PIN=$ENV{MIA_AUDIO_IRQ_PIN})
endif()

if(DEFINED ENV{MIA_SD_SPI_INSTANCE})
    target_compile_definitions(mia PRIVATE MIA_SD_SPI_INSTANCE=$ENV{MIA_SD_SPI_INSTANCE})
endif()

if(DEFINED ENV{MIA_SD_MISO_PIN})
    target_compile_definitions(mia PRIVATE MIA_SD_MISO_PIN=$ENV{MIA_SD_MISO_PIN})
endif()

if(DEFINED ENV{MIA_SD_CS_PIN})
    target_compile_definitions(mia PRIVATE MIA_SD_CS_PIN=$ENV{MIA_SD_CS_PIN})
endif()

if(DEFINED ENV{MIA_SD_SCK_PIN})
    target_compile_definitions(mia PRIVATE MIA_SD_SCK_PIN=$ENV{MIA_SD_SCK_PIN})
endif()

if(DEFINED ENV{MIA_SD_MOSI_PIN})
    target_compile_definitions(mia PRIVATE MIA_SD_MOSI_PIN=$ENV{MIA_SD_MOSI_PIN})
endif()

if(DEFINED ENV{MIA_SD_SPI_FAST_BAUD})
    target_compile_definitions(mia PRIVATE MIA_SD_SPI_FAST_BAUD=$ENV{MIA_SD_SPI_FAST_BAUD})
endif()

if(DEFINED ENV{MIA_SD_SERVICE_BUDGET_US})
    target_compile_definitions(mia PRIVATE MIA_SD_SERVICE_BUDGET_US=$ENV{MIA_SD_SERVICE_BUDGET_US})
endif()

if(DEFINED ENV{MIA_SD_WAIT_SERVICE_AFTER_US})
    target_compile_definitions(mia PRIVATE MIA_SD_WAIT_SERVICE_AFTER_US=$ENV{MIA_SD_WAIT_SERVICE_AFTER_US})
endif()

# MIA_DIAG: the diagnostic build (make diag) adds the bus event trace to
# core 1's action loop and the console's `trace` command. Normal builds leave
# it off, so their action loop has no trace code. See docs/diagnostics.md.
option(MIA_DIAG "Build the diagnostic firmware with the bus event trace" OFF)
if(MIA_DIAG)
    target_compile_definitions(mia PRIVATE MIA_DIAG=1)
endif()

# MIA_INPUT_DEFAULT_MODE: wifi (default) or console.
if(DEFINED ENV{MIA_INPUT_DEFAULT_MODE})
    string(TOLOWER "$ENV{MIA_INPUT_DEFAULT_MODE}" _input_default_mode)
    if(_input_default_mode STREQUAL "console")
        target_compile_definitions(mia PRIVATE MIA_INPUT_DEFAULT_MODE=0)
    else()
        target_compile_definitions(mia PRIVATE MIA_INPUT_DEFAULT_MODE=1)
    endif()
else()
    target_compile_definitions(mia PRIVATE MIA_INPUT_DEFAULT_MODE=1)
endif()
