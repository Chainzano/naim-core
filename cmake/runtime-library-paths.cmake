include_guard(GLOBAL)
# Release archives and container artifacts keep private runtime libraries next
# to their native executables. Preserve other loader paths, including CEF.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  list(PREPEND CMAKE_BUILD_RPATH "$ORIGIN/runtime-libs")
  list(PREPEND CMAKE_INSTALL_RPATH "$ORIGIN/runtime-libs")
  list(REMOVE_DUPLICATES CMAKE_BUILD_RPATH)
  list(REMOVE_DUPLICATES CMAKE_INSTALL_RPATH)
endif()
