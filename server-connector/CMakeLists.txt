# Server connector module (task delegation relay).
#
#   naim-server-connector-core   relay and store. The HTTP server support and
#                                the client of the controllers come from
#                                naim-http. It must not need naim-control.
#   naim-server-connector        thin executable (main.cpp).

file(GLOB_RECURSE NAIM_SERVER_CONNECTOR_CORE_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
list(FILTER NAIM_SERVER_CONNECTOR_CORE_SOURCES EXCLUDE REGEX "_tests\\.cpp$")

add_library(naim-server-connector-core ${NAIM_SERVER_CONNECTOR_CORE_SOURCES})
target_include_directories(
  naim-server-connector-core PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
target_link_libraries(
  naim-server-connector-core
  PUBLIC
    naim-common
    naim-http
)
naim_enable_strict_warnings(naim-server-connector-core)
naim_package_library(naim-server-connector-core Connector)

add_executable(naim-server-connector main.cpp)
target_link_libraries(naim-server-connector PRIVATE naim-server-connector-core)
naim_enable_strict_warnings(naim-server-connector)
