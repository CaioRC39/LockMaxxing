# =============================================================================
# CMakeLists.txt - ESP-IDF project root file
# =============================================================================
#
# This file is the ENTRY POINT of the build system.
# It does NOT list .c files, does NOT define pins, does NOT configure Wi-Fi.
# It only:
#   1. Requires a minimum CMake version
#   2. Imports the ESP-IDF build system
#   3. Declares the project name
#
# Everything else (target esp32s3, PSRAM, components, partitions) is
# configured in sdkconfig.defaults and sdkconfig, not here.
# =============================================================================

# Minimum CMake version required by ESP-IDF v5.x.
# If your CMake is older, the build fails with a clear message.
cmake_minimum_required(VERSION 3.16)

# Imports the ESP-IDF "project.cmake".
# The IDF_PATH environment variable is set by the VS Code extension or by
# the ESP-IDF export.sh / export.bat script.
# This include loads:
#   - the correct toolchain (xtensa-esp32s3-elf-gcc, if target = esp32s3)
#   - the component discovery system (main/, components/,
#     managed_components/)
#   - the rules to generate the bootloader, partition table and app .bin
include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# Declares the project. The name "LockMaxxing" becomes the name of the
# final .bin (e.g., build/LockMaxxing.bin) and of the debug .elf.
# It is not the folder name - it can be different, but keeping them equal
# is cleaner.
project(LockMaxxing)