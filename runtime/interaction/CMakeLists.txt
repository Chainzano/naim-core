# Interaction runtime module.
#
#   naim-interaction-runtime  interaction runtime server and prompt budgeting.
#                             The interaction services it drives live in
#                             naim-control.
#   naim-interactiond         thin executable (main.cpp), non-Windows only.

file(GLOB_RECURSE NAIM_INTERACTION_RUNTIME_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
list(FILTER NAIM_INTERACTION_RUNTIME_SOURCES EXCLUDE REGEX "_tests\\.cpp$")

add_library(naim-interaction-runtime ${NAIM_INTERACTION_RUNTIME_SOURCES})
target_include_directories(
  naim-interaction-runtime PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
target_link_libraries(
  naim-interaction-runtime
  PUBLIC
    naim-common
    naim-http
    naim-control
  PRIVATE
    CURL::libcurl
)
naim_enable_strict_warnings(naim-interaction-runtime)
naim_package_library(naim-interaction-runtime Runtime::Interaction)

if(NOT WIN32)
  add_executable(naim-interactiond main.cpp)
  target_link_libraries(
    naim-interactiond
    PRIVATE
      naim-interaction-runtime
      Threads::Threads
  )
  naim_enable_strict_warnings(naim-interactiond)
endif()
