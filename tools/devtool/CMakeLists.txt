# Devtool CLI (development helper). Standalone tool, non-Windows only.

file(GLOB_RECURSE NAIM_DEVTOOL_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")

add_executable(naim-devtool ${NAIM_DEVTOOL_SOURCES})
target_include_directories(naim-devtool PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(
  naim-devtool
  PRIVATE
    nlohmann_json::nlohmann_json
    Threads::Threads
)
naim_enable_strict_warnings(naim-devtool)
