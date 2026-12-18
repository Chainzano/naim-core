# Skills runtime module.
#
#   naim-skills-runtime       skills catalog/store and HTTP server. The HTTP
#                             transport comes from naim-http.
#   naim-skillsd              thin executable (main.cpp), non-Windows only.

file(GLOB_RECURSE NAIM_SKILLS_RUNTIME_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
list(FILTER NAIM_SKILLS_RUNTIME_SOURCES EXCLUDE REGEX "_tests\\.cpp$")

add_library(naim-skills-runtime ${NAIM_SKILLS_RUNTIME_SOURCES})
target_include_directories(
  naim-skills-runtime PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
target_link_libraries(
  naim-skills-runtime
  PUBLIC
    naim-common
    naim-http
  PRIVATE
    unofficial::sqlite3::sqlite3
)
naim_enable_strict_warnings(naim-skills-runtime)
naim_package_library(naim-skills-runtime Runtime::Skills)

if(NOT WIN32)
  add_executable(naim-skillsd main.cpp)
  target_link_libraries(naim-skillsd PRIVATE naim-skills-runtime)
  naim_enable_strict_warnings(naim-skillsd)
endif()
