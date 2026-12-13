cmake_minimum_required(VERSION 3.22)
if(NOT CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux" OR NOT executables OR
   NOT IS_ABSOLUTE "${destination}" OR EXISTS "${destination}" OR
   IS_SYMLINK "${destination}")
  message(FATAL_ERROR "Use Linux native executables and a fresh absolute runtime library directory")
endif()
foreach(binary IN LISTS executables)
  if(NOT IS_ABSOLUTE "${binary}" OR NOT EXISTS "${binary}" OR IS_DIRECTORY "${binary}")
    message(FATAL_ERROR "A native runtime artifact is missing: ${binary}")
  endif()
endforeach()
# Resolve ICU's actual ELF dependencies. Do not copy a host libc, C++ runtime,
# driver or arbitrary library merely because the build host links it.
# A ROCm build also links Hostd GPU telemetry to AMD SMI. The Hostd image has
# no ROCm, so the library goes into the same bundle (it needs only libc and
# libstdc++).
file(GET_RUNTIME_DEPENDENCIES
  EXECUTABLES ${executables}
  RESOLVED_DEPENDENCIES_VAR libraries
  UNRESOLVED_DEPENDENCIES_VAR missing
  CONFLICTING_DEPENDENCIES_PREFIX conflicts
  PRE_INCLUDE_REGEXES "^libicu[^/]*\\.so(\\.|$)" "^libamd_smi\\.so(\\.|$)"
  PRE_EXCLUDE_REGEXES ".*")
if(missing OR conflicts_FILENAMES)
  message(FATAL_ERROR "The native ICU runtime is incomplete or has conflicting library identities: ${missing};${conflicts_FILENAMES}")
endif()
if(libraries)
  find_program(patchelf NAMES patchelf REQUIRED)
endif()
file(MAKE_DIRECTORY "${destination}")
set(staged_libraries)
foreach(library IN LISTS libraries)
  file(COPY "${library}" DESTINATION "${destination}" FOLLOW_SYMLINK_CHAIN)
  file(REAL_PATH "${library}" original)
  get_filename_component(filename "${original}" NAME)
  list(APPEND staged_libraries "${destination}/${filename}")
endforeach()
list(REMOVE_DUPLICATES staged_libraries)
foreach(library IN LISTS staged_libraries)
  # Executable RUNPATH is not transitive. ICU's own data dependency must also
  # resolve inside this fresh bundle, without a host mount or global loader env.
  execute_process(COMMAND "${patchelf}" --set-rpath "$ORIGIN" "${library}"
                  COMMAND_ERROR_IS_FATAL ANY)
endforeach()
# Also retain an empty, static-runtime directory in the Docker context.
file(WRITE "${destination}/.naim-unicode-runtime" "naim.unicode-runtime.v1\n")
