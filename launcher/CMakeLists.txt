# Launcher module.
#
#   naim-launcher-core   installation and services of a node (Naim::Install).
#                        It reads no command line.

file(GLOB_RECURSE NAIM_LAUNCHER_CORE_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
list(FILTER NAIM_LAUNCHER_CORE_SOURCES EXCLUDE REGEX "_tests\\.cpp$")

add_library(naim-launcher-core ${NAIM_LAUNCHER_CORE_SOURCES})
target_include_directories(naim-launcher-core PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
target_link_libraries(
  naim-launcher-core
  PUBLIC
    naim-common
    naim-hostd-core
)
naim_enable_strict_warnings(naim-launcher-core)
naim_package_library(naim-launcher-core Install)
