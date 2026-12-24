# Hostd module.
#
#   naim-hostd-core   the node agent (Naim::Host). The program naim-cli runs it.

file(GLOB_RECURSE NAIM_HOSTD_CORE_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
list(FILTER NAIM_HOSTD_CORE_SOURCES EXCLUDE REGEX "_tests\\.cpp$")

add_library(naim-hostd-core ${NAIM_HOSTD_CORE_SOURCES})
target_include_directories(naim-hostd-core PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
target_link_libraries(naim-hostd-core PUBLIC naim-common PRIVATE naim-client)
if(TARGET zstd::libzstd_shared)
  target_link_libraries(naim-hostd-core PRIVATE zstd::libzstd_shared)
else()
  target_link_libraries(naim-hostd-core PRIVATE zstd::libzstd_static)
endif()
if(NAIM_ENABLE_TESTS)
  # Test-only hooks exposed via hostd_runtime_http_proxy.h and
  # hostd_peer_service.h.
  target_compile_definitions(naim-hostd-core PUBLIC
    "$<BUILD_INTERFACE:NAIM_HOSTD_RUNTIME_HTTP_PROXY_TESTING>"
    "$<BUILD_INTERFACE:NAIM_HOSTD_PEER_SERVICE_TESTING>")
endif()
if(WIN32)
  target_link_libraries(naim-hostd-core PRIVATE ws2_32)
endif()
naim_enable_strict_warnings(naim-hostd-core)
naim_package_library(naim-hostd-core Host)
if(NAIM_RUNTIME_BACKEND_DEFINITION)
  target_compile_definitions(naim-hostd-core
    INTERFACE "$<INSTALL_INTERFACE:${NAIM_RUNTIME_BACKEND_DEFINITION}>")
endif()
