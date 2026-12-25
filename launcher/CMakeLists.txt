# Launcher module.
#
#   naim-launcher-core   installation and services of a node (Naim::Install).
#                        It reads no command line.

file(GLOB_RECURSE NAIM_LAUNCHER_CORE_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
list(FILTER NAIM_LAUNCHER_CORE_SOURCES EXCLUDE REGEX "_tests\\.cpp$")

add_library(naim-launcher-core ${NAIM_LAUNCHER_CORE_SOURCES})
target_include_directories(naim-launcher-core PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
# "naim-cli node install" and "naim-cli node security" write these files, and they have no
# other file than the program.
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
  if(MSVC)
    # Split the raw literal at line ends without changing the installed bytes.
    string(REPLACE "\n" ")NAIM_FILE\" \"\\n\"\nR\"NAIM_FILE(" ${variable} "${${variable}}")
  endif()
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
