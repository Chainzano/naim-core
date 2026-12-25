# Install and export rules of the Naim CMake package.
#
# A consumer uses the installed package with
#   find_package(Naim CONFIG REQUIRED COMPONENTS Common Control Api Host)
# and links the namespaced targets (Naim::Common, Naim::Control, ...).

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

set(NAIM_PACKAGE_INSTALL_DIR "${CMAKE_INSTALL_LIBDIR}/cmake/Naim")
set(NAIM_PACKAGE_SHARE_DIR "${CMAKE_INSTALL_DATADIR}/naim")

# Builds every library of the installed package.
add_custom_target(naim-package)

# naim_package_library(<target> <export name> [IN_TREE_ONLY])
#
# Gives <target> the name Naim::<export name> in the build tree. Without
# IN_TREE_ONLY it also installs the library and its public headers
# (include/**/*.h) and adds it to the exported package.
function(naim_package_library target export_name)
  cmake_parse_arguments(arg "IN_TREE_ONLY" "" "" ${ARGN})
  add_library(Naim::${export_name} ALIAS ${target})
  set_target_properties(${target} PROPERTIES EXPORT_NAME ${export_name})
  if(arg_IN_TREE_ONLY)
    return()
  endif()
  add_dependencies(naim-package ${target})
  install(TARGETS ${target} EXPORT NaimTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT Naim
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT Naim
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT Naim
    INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
  install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/include/"
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    COMPONENT Naim
    FILES_MATCHING PATTERN "*.h")
endfunction()

# Installs the files that a consumer needs and that are not in the CMake targets.
# Files with a path in this repository keep it below share/naim.
function(_naim_install_package_files)
  install(FILES
      "${PROJECT_SOURCE_DIR}/contracts/naim-contracts.json"
      "${CMAKE_BINARY_DIR}/naim-runtime-backend.txt"
    DESTINATION ${NAIM_PACKAGE_SHARE_DIR} COMPONENT Naim)

  # The files of the image of naim-cli and the scripts that make it.
  install(DIRECTORY "${PROJECT_SOURCE_DIR}/runtime/common/skills"
    DESTINATION ${NAIM_PACKAGE_SHARE_DIR}/runtime/common COMPONENT Naim)
  foreach(file IN ITEMS
      runtime/common/install-huggingface-client.sh
      runtime/common/hugging_face_auth.py
      scripts/naim-runtime-network.py
      scripts/naim-skill-runner-cgroup.py
      scripts/security/naim-skill-runner.seccomp.json
      scripts/stage-native-executable.sh
      scripts/stage-unicode-runtime.sh
      scripts/stage-unicode-runtime.cmake)
    get_filename_component(folder "${file}" DIRECTORY)
    install(FILES "${PROJECT_SOURCE_DIR}/${file}"
      DESTINATION ${NAIM_PACKAGE_SHARE_DIR}/${folder} COMPONENT Naim)
  endforeach()
  # Only a build with the llama.cpp runtime makes the recipe of the base image.
  set(base_recipe "${CMAKE_BINARY_DIR}/generated/runtime/base/Dockerfile")
  if(EXISTS "${base_recipe}")
    install(FILES "${base_recipe}"
      DESTINATION ${NAIM_PACKAGE_SHARE_DIR}/runtime/base COMPONENT Naim)
  endif()

  install(FILES "${PROJECT_SOURCE_DIR}/LICENSE" "${PROJECT_SOURCE_DIR}/COPYING"
    DESTINATION ${NAIM_PACKAGE_SHARE_DIR}/licenses COMPONENT Naim)
  install(FILES "${naim_http_decoder_SOURCE_DIR}/LICENSE"
    DESTINATION ${NAIM_PACKAGE_SHARE_DIR}/licenses/cpp-httplib COMPONENT Naim)

  # The tests of a consumer start a controller and an HTTP server.
  install(FILES "${PROJECT_SOURCE_DIR}/tests/api_routes/controller_fixture.py"
    DESTINATION ${NAIM_PACKAGE_SHARE_DIR}/tests COMPONENT Naim)
  install(FILES "${naim_http_decoder_SOURCE_DIR}/httplib.h"
    DESTINATION ${NAIM_PACKAGE_SHARE_DIR}/tests/include COMPONENT Naim)
endfunction()

# Writes the package configuration, version and target files. Call it once,
# after every module is added.
function(naim_install_package)
  add_dependencies(naim-package naim_execution_runtime naim_execution_vterm)
  if(TARGET naim-skill-sandbox)
    add_dependencies(naim-package naim-skill-sandbox)
  endif()
  _naim_install_package_files()
  configure_package_config_file(
    "${PROJECT_SOURCE_DIR}/cmake/NaimConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/NaimConfig.cmake"
    INSTALL_DESTINATION ${NAIM_PACKAGE_INSTALL_DIR}
    PATH_VARS NAIM_PACKAGE_SHARE_DIR)
  write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/NaimConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMinorVersion)
  install(FILES
      "${CMAKE_CURRENT_BINARY_DIR}/NaimConfig.cmake"
      "${CMAKE_CURRENT_BINARY_DIR}/NaimConfigVersion.cmake"
      "${PROJECT_SOURCE_DIR}/cmake/NaimWarnings.cmake"
      "${PROJECT_SOURCE_DIR}/cmake/runtime-library-paths.cmake"
    DESTINATION ${NAIM_PACKAGE_INSTALL_DIR}
    COMPONENT Naim)
  install(EXPORT NaimTargets
    NAMESPACE Naim::
    DESTINATION ${NAIM_PACKAGE_INSTALL_DIR}
    COMPONENT Naim)
endfunction()
