# HTTP module: the low-level HTTP layer (Naim::Http).
#
#   naim-http   request and response types, the HTTP client transport, the
#               client of other controllers (libcurl), the network manager,
#               the server support code and the shared upstream error types.
#               It has no router and no route handlers: these are in
#               Naim::Api (api/).

file(GLOB_RECURSE NAIM_HTTP_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
list(FILTER NAIM_HTTP_SOURCES EXCLUDE REGEX "_tests\\.cpp$")

add_library(naim-http ${NAIM_HTTP_SOURCES})
target_include_directories(naim-http PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
target_link_libraries(
  naim-http
  PUBLIC
    naim-common
    nlohmann_json::nlohmann_json
  PRIVATE
    CURL::libcurl
    $<BUILD_INTERFACE:naim-http-decoder-headers>
)
if(WIN32)
  target_link_libraries(naim-http PRIVATE ws2_32)
endif()
naim_enable_strict_warnings(naim-http)
naim_package_library(naim-http Http)
