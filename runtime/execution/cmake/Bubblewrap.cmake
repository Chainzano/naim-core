include_guard(GLOBAL)
include(ExternalProject)
find_program(NAIM_EXECUTION_MESON meson REQUIRED)
find_program(NAIM_EXECUTION_NINJA ninja REQUIRED)
FetchContent_Declare(naim_execution_bubblewrap
  GIT_REPOSITORY https://github.com/containers/bubblewrap.git
  GIT_TAG 2a76602a8c71f36c1527cf9fc3417d9149822e0c
  SOURCE_SUBDIR naim-download-only)
FetchContent_MakeAvailable(naim_execution_bubblewrap)
set(naim_bwrap_build "${CMAKE_CURRENT_BINARY_DIR}/bubblewrap-build")
ExternalProject_Add(naim_execution_bwrap_build
  SOURCE_DIR "${naim_execution_bubblewrap_SOURCE_DIR}"
  BINARY_DIR "${naim_bwrap_build}"
  DOWNLOAD_COMMAND "" UPDATE_COMMAND ""
  CONFIGURE_COMMAND "${NAIM_EXECUTION_MESON}" setup
    "${naim_bwrap_build}" "${naim_execution_bubblewrap_SOURCE_DIR}"
    --buildtype=release -Dtests=false -Dman=disabled
    -Dbash_completion=disabled -Dzsh_completion=disabled
  BUILD_COMMAND "${NAIM_EXECUTION_MESON}" compile -C "${naim_bwrap_build}" -j 4
  INSTALL_COMMAND ""
  BUILD_BYPRODUCTS "${naim_bwrap_build}/bwrap")
install(PROGRAMS "${naim_bwrap_build}/bwrap"
  DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/naim-execution COMPONENT NaimExecutionSandbox)
install(FILES "${naim_execution_bubblewrap_SOURCE_DIR}/COPYING"
  "${naim_execution_bubblewrap_SOURCE_DIR}/COPYING.LIB"
  "${naim_execution_bubblewrap_SOURCE_DIR}/LICENSE"
  DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/naim-execution/bubblewrap COMPONENT NaimExecutionSandbox)
