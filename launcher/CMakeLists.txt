# Launcher module.
#
#   naim-launcher-core   all launcher logic except the entry point.
#   naim-node            thin executable (main.cpp). Hostd logic is reused
#                        from naim-hostd-core (previously those sources were
#                        recompiled into the launcher target).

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
if(NAIM_ENABLE_TESTS)
  # Test-only hooks exposed via hostd_peer_service.h.
  target_compile_definitions(naim-launcher-core PUBLIC "$<BUILD_INTERFACE:NAIM_HOSTD_PEER_SERVICE_TESTING>")
endif()
naim_enable_strict_warnings(naim-launcher-core)
naim_package_library(naim-launcher-core Install)

add_executable(naim-node main.cpp)
target_link_libraries(
  naim-node
  PRIVATE
    naim-launcher-core
    naim-hostd-core
)
if(UNIX AND NOT APPLE)
  target_link_libraries(naim-node PRIVATE Threads::Threads)
endif()
naim_enable_strict_warnings(naim-node)
