# API module: the HTTP API of the control node (Naim::Api).
#
#   naim-api   HTTP server, router, route handlers (*_http_service,
#              *_http_support), interaction streams, task delegation
#              endpoint and the MCP endpoint and operations. ControlNode is
#              the complete server of a control node. The library uses the
#              domain services of Naim::Control. Naim::Control does not
#              depend on this library.

file(GLOB_RECURSE NAIM_API_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
list(FILTER NAIM_API_SOURCES EXCLUDE REGEX "_tests\\.cpp$")

add_library(naim-api ${NAIM_API_SOURCES})
target_include_directories(naim-api PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
target_link_libraries(
  naim-api
  PUBLIC
    naim-control
    naim-common
    naim-http
    naim-operations
  PRIVATE
    CURL::libcurl
    nlohmann_json_schema_validator::validator
)
naim_enable_strict_warnings(naim-api)
naim_package_library(naim-api Api)
