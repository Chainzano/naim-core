# Launcher module.
#
#   naim-launcher-core   installation and services of a node, and the run of
#                        the old programs (Naim::Install). It reads no command
#                        line.
#   naim-launcher-app    command line of naim-node (app/). It is not part of
#                        the installed package.
#   naim-node            thin executable (main.cpp) over the app library.

file(GLOB_RECURSE NAIM_LAUNCHER_CORE_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
list(FILTER NAIM_LAUNCHER_CORE_SOURCES EXCLUDE REGEX "_tests\\.cpp$")

add_library(naim-launcher-core ${NAIM_LAUNCHER_CORE_SOURCES})
target_include_directories(naim-launcher-core PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
# "naim-cli node install" writes these files, and it has no other file than the program.
foreach(file IN ITEMS
    "NAIM_RUNTIME_NETWORK_PROGRAM=naim-runtime-network.py"
    "NAIM_SKILL_RUNNER_CGROUP_PROGRAM=naim-skill-runner-cgroup.py"
    "NAIM_SKILL_RUNNER_SECCOMP=security/naim-skill-runner.seccomp.json"
    "NAIM_GPU_RUNTIME_PROFILE=security/naim-gpu-runtime.apparmor"
    "NAIM_CONTAINER_RUNTIME_PROFILE=security/naim-container-runtime.apparmor"
    "NAIM_SKILL_RUNNER_PROFILE=security/naim-skill-runner.apparmor")
  string(REGEX MATCH "^([^=]+)=(.+)$" _ "${file}")
  set(variable "${CMAKE_MATCH_1}")
  set(source "${PROJECT_SOURCE_DIR}/scripts/${CMAKE_MATCH_2}")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${source}")
  file(READ "${source}" ${variable})
endforeach()
configure_file(templates/node_security_files_content.h.in
  "${CMAKE_CURRENT_BINARY_DIR}/generated/node_security_files_content.h" @ONLY)
target_include_directories(naim-launcher-core PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_link_libraries(
  naim-launcher-core
  PUBLIC
    naim-common
    naim-hostd-core
)
naim_enable_strict_warnings(naim-launcher-core)
naim_package_library(naim-launcher-core Install)

file(GLOB_RECURSE NAIM_LAUNCHER_APP_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/app/src/*.cpp")
list(FILTER NAIM_LAUNCHER_APP_SOURCES EXCLUDE REGEX "_tests\\.cpp$")
add_library(naim-launcher-app ${NAIM_LAUNCHER_APP_SOURCES})
target_include_directories(naim-launcher-app PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/app/include")
target_link_libraries(naim-launcher-app PUBLIC naim-launcher-core)
naim_enable_strict_warnings(naim-launcher-app)

add_executable(naim-node main.cpp)
target_link_libraries(naim-node PRIVATE naim-launcher-app)
if(UNIX AND NOT APPLE)
  target_link_libraries(naim-node PRIVATE Threads::Threads)
endif()
naim_enable_strict_warnings(naim-node)
