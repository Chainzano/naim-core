# Install and export rules of the Naim CMake package.
#
# A consumer uses the installed package with
#   find_package(Naim CONFIG REQUIRED COMPONENTS Common Control Api Host)
# and links the namespaced targets (Naim::Common, Naim::Control, ...).

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

set(NAIM_PACKAGE_INSTALL_DIR "${CMAKE_INSTALL_LIBDIR}/cmake/Naim")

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

# Writes the package configuration, version and target files. Call it once,
# after every module is added.
function(naim_install_package)
  configure_package_config_file(
    "${PROJECT_SOURCE_DIR}/cmake/NaimConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/NaimConfig.cmake"
    INSTALL_DESTINATION ${NAIM_PACKAGE_INSTALL_DIR})
  write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/NaimConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMinorVersion)
  install(FILES
      "${CMAKE_CURRENT_BINARY_DIR}/NaimConfig.cmake"
      "${CMAKE_CURRENT_BINARY_DIR}/NaimConfigVersion.cmake"
    DESTINATION ${NAIM_PACKAGE_INSTALL_DIR}
    COMPONENT Naim)
  install(EXPORT NaimTargets
    NAMESPACE Naim::
    DESTINATION ${NAIM_PACKAGE_INSTALL_DIR}
    COMPONENT Naim)
endfunction()
