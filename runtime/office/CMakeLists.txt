# Agent office runtime module.
#
#   naim-office-runtime       office store, scheduler, orchestrator and HTTP
#                             server. The HTTP transport
#                             comes from naim-http.
#   naim-officed              thin executable (main.cpp), non-Windows only.
#                             It ships in the skills-runtime image.

file(GLOB_RECURSE NAIM_OFFICE_RUNTIME_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
list(FILTER NAIM_OFFICE_RUNTIME_SOURCES EXCLUDE REGEX "_tests\\.cpp$")

add_library(naim-office-runtime ${NAIM_OFFICE_RUNTIME_SOURCES})
target_include_directories(
  naim-office-runtime PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
target_link_libraries(
  naim-office-runtime
  PUBLIC
    naim-common
    naim-http
  PRIVATE
    nlohmann_json_schema_validator::validator
    unofficial::sqlite3::sqlite3
)
naim_enable_strict_warnings(naim-office-runtime)
naim_package_library(naim-office-runtime Runtime::Office)

if(NOT WIN32)
  add_executable(naim-officed main.cpp)
  target_link_libraries(naim-officed PRIVATE naim-office-runtime)
  naim_enable_strict_warnings(naim-officed)
endif()
