# Operations module: the operation registry (Naim::Operations).
#
#   naim-operations   one entry for each operation of the platform (name,
#                     module, HTTP route, input schema, read or apply), the
#                     exempt routes, and the route table of both. It does not
#                     call other NAIM libraries.

file(GLOB_RECURSE NAIM_OPERATIONS_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
list(FILTER NAIM_OPERATIONS_SOURCES EXCLUDE REGEX "_tests\\.cpp$")

add_library(naim-operations ${NAIM_OPERATIONS_SOURCES})
target_include_directories(naim-operations PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
target_link_libraries(naim-operations PUBLIC nlohmann_json::nlohmann_json)
naim_enable_strict_warnings(naim-operations)
naim_package_library(naim-operations Operations)
