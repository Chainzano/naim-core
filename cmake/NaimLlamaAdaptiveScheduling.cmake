function(naim_stage_llama_scheduling source out lending_out)
  find_package(Git REQUIRED)
  set(lending_patch "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../runtime/infer/patches/llama-interactive-lending-b13710.patch")
  set(timings_patch "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../runtime/infer/patches/llama-phase-timings-b13710.patch")
  set(patch "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../runtime/infer/patches/llama-adaptive-scheduling-b13710.patch")
  set(draft_patch "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../runtime/infer/patches/llama-draft-compute-b13710.patch")
  set(gpu_patch "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../runtime/infer/patches/llama-draft-gpu-b13710.patch")
  set(mmq_patch "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../runtime/infer/patches/llama-mmq-store-b13710.patch")
  set(compact_patch "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../runtime/infer/patches/llama-draft-compact-b13710.patch")
  set(prefill_patch "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../runtime/infer/patches/llama-mmq-prefill-b13710.patch")
  set(staged "${CMAKE_CURRENT_BINARY_DIR}/naim-llama-adaptive-src")
  set(work "${CMAKE_CURRENT_BINARY_DIR}/naim-llama-adaptive-work")
  if(NOT NAIM_LLAMA_CPP_ADAPTIVE_SCHEDULING)
    set(staged "${CMAKE_CURRENT_BINARY_DIR}/naim-llama-lending-src")
    set(work "${CMAKE_CURRENT_BINARY_DIR}/naim-llama-lending-work")
  endif()
  file(REAL_PATH "${source}" source)
  file(REAL_PATH "${CMAKE_CURRENT_BINARY_DIR}" build)
  set(require_lending ${NAIM_LLAMA_CPP_ADAPTIVE_SCHEDULING})
  if(NOT NAIM_LLAMA_CPP_SOURCE_DIR AND
     NAIM_LLAMA_CPP_GIT_TAG STREQUAL "5090ef2882aa8c665218b633b840ef48afd186c0" AND
     NAIM_LLAMA_CPP_GIT_REPOSITORY STREQUAL "https://github.com/ggml-org/llama.cpp.git")
    set(require_lending ON)
  endif()
  set(${out} "${source}" PARENT_SCOPE)
  set(${lending_out} OFF PARENT_SCOPE)
  cmake_path(IS_PREFIX source "${build}" NORMALIZE build_in_source)
  if(build_in_source)
    message(FATAL_ERROR "Put the NAIM build directory outside the llama.cpp source directory.")
  endif()
  set(original_files
    tools/server/server-context.cpp
    tools/server/server-task.h
    tools/server/server-common.cpp
    tools/server/server-common.h
    tools/server/server-queue.cpp)
  set(added_files tools/server/server-naim-interactive-lending.h)
  if(NAIM_LLAMA_CPP_ADAPTIVE_SCHEDULING)
    list(APPEND original_files
      src/llama-context.cpp
      src/llama-context.h
      src/llama-ext.h
      src/models/dflash2.cpp
      ggml/src/ggml-cpu/ops.cpp
      ggml/src/ggml-cuda/internal-ops.cu
      ggml/src/ggml-cuda/mmq.cuh
      common/speculative.cpp
      ggml/src/ggml-cuda/top-k.cu
      tests/CMakeLists.txt)
    list(APPEND added_files tools/server/server-adaptive-scheduling.h tests/test-server-adaptive-scheduling.cpp)
  endif()
  foreach(path IN LISTS original_files)
    if(NOT EXISTS "${source}/${path}")
      if(require_lending)
        message(FATAL_ERROR "Missing llama.cpp source file ${path}. Use llama.cpp b13710.")
      endif()
      message(STATUS "NAIM interactive lending is unavailable for this llama.cpp source")
      return()
    endif()
  endforeach()

  foreach(root IN ITEMS "${source}" "${staged}" "${work}")
    foreach(path IN ITEMS "" "/src" "/src/models" "/ggml/src/ggml-cpu" "/common" "/ggml" "/ggml/src" "/ggml/src/ggml-cuda" "/tools" "/tools/server" "/tests")
      if(IS_SYMLINK "${root}${path}")
        message(FATAL_ERROR "The adaptive scheduling patch cannot use a symbolic link at ${root}${path}")
      endif()
    endforeach()
    foreach(path IN LISTS original_files added_files)
      if(IS_SYMLINK "${root}/${path}")
        message(FATAL_ERROR "The adaptive scheduling patch cannot use a symbolic link at ${root}/${path}")
      endif()
    endforeach()
  endforeach()

  file(MAKE_DIRECTORY "${work}/src/models" "${work}/ggml/src/ggml-cpu" "${work}/common" "${work}/ggml/src/ggml-cuda" "${work}/tools/server" "${work}/tests")
  # Git for Windows can check out both the sources and the patch with CRLF.
  foreach(path IN LISTS original_files)
    file(READ "${source}/${path}" contents)
    string(REPLACE "\r\n" "\n" contents "${contents}")
    file(WRITE "${work}/${path}" "${contents}")
  endforeach()
  foreach(path IN LISTS added_files)
    if(EXISTS "${source}/${path}")
      message(FATAL_ERROR "The supplied llama.cpp source already contains ${path}. Use an unpatched b13710 source.")
    endif()
    file(REMOVE "${work}/${path}")
  endforeach()

  if(NAIM_LLAMA_CPP_ADAPTIVE_SCHEDULING)
    file(READ "${patch}" contents)
    if(NAIM_LLAMA_CPP_DRAFT_COMPUTE)
      file(READ "${draft_patch}" draft_contents)
      string(APPEND contents "\n${draft_contents}")
    endif()
    if(NAIM_LLAMA_CPP_DRAFT_GPU)
      file(READ "${gpu_patch}" gpu_contents)
      file(READ "${compact_patch}" compact_contents)
      string(APPEND contents "\n${gpu_contents}\n${compact_contents}")
    endif()
    if(NAIM_LLAMA_CPP_MMQ_PREFILL)
      file(READ "${prefill_patch}" prefill_contents)
      string(APPEND contents "\n${prefill_contents}")
    endif()
    if(NAIM_LLAMA_CPP_MMQ_STORE)
      file(READ "${mmq_patch}" mmq_contents)
      string(APPEND contents "\n${mmq_contents}")
    endif()
    string(REPLACE "\r\n" "\n" contents "${contents}")
    file(WRITE "${work}/llama.patch" "${contents}")
    # Keep git from finding a repository above the build tree.
    execute_process(
      COMMAND "${CMAKE_COMMAND}" -E env --unset=GIT_DIR --unset=GIT_WORK_TREE
        "GIT_CEILING_DIRECTORIES=${build}"
        "${GIT_EXECUTABLE}" -c core.autocrlf=false apply --whitespace=error-all llama.patch
      WORKING_DIRECTORY "${work}"
      RESULT_VARIABLE result ERROR_VARIABLE error)
    if(NOT result STREQUAL "0")
      message(FATAL_ERROR "Cannot apply the adaptive scheduling patch. Use llama.cpp b13710.\n${error}")
    endif()
  endif()

  file(READ "${lending_patch}" contents)
  if(NOT NAIM_LLAMA_CPP_ADAPTIVE_SCHEDULING)
    # Adaptive scheduling already records the same queue and launch times.
    file(READ "${timings_patch}" phase_timings)
    string(APPEND contents "\n${phase_timings}")
  endif()
  string(REPLACE "\r\n" "\n" contents "${contents}")
  file(WRITE "${work}/lending.patch" "${contents}")
  execute_process(
    COMMAND "${CMAKE_COMMAND}" -E env --unset=GIT_DIR --unset=GIT_WORK_TREE
      "GIT_CEILING_DIRECTORIES=${build}"
      "${GIT_EXECUTABLE}" -c core.autocrlf=false apply --whitespace=error-all lending.patch
    WORKING_DIRECTORY "${work}"
    RESULT_VARIABLE lending_result ERROR_VARIABLE lending_error)
  if(NOT lending_result STREQUAL "0")
    if(require_lending)
      message(FATAL_ERROR "Cannot apply the interactive lending patch. Use llama.cpp b13710.\n${lending_error}")
    endif()
    # Other revisions and hardware forks still build with their native scheduler.
    message(STATUS "NAIM interactive lending is unavailable for this llama.cpp source")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
      "${lending_patch}" "${timings_patch}" "${source}/tools/server/server-context.cpp"
      "${source}/tools/server/server-task.h")
    return()
  endif()

  # Preserve timestamps when the source bytes do not change.
  set(exclude_files "${original_files}")
  list(TRANSFORM exclude_files REPLACE "[.]" "[.]")
  list(JOIN exclude_files "|" exclude_pattern)
  file(COPY "${source}/" DESTINATION "${staged}"
    PATTERN ".git" EXCLUDE
    REGEX "/(${exclude_pattern})$" EXCLUDE)
  foreach(path IN LISTS original_files added_files)
    file(COPY_FILE "${work}/${path}" "${staged}/${path}" ONLY_IF_DIFFERENT)
  endforeach()

  file(GLOB_RECURSE sources LIST_DIRECTORIES false RELATIVE "${source}" CONFIGURE_DEPENDS "${source}/*")
  list(FILTER sources EXCLUDE REGEX "^[.]git(/|$)")
  list(TRANSFORM sources PREPEND "${source}/")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${patch}" "${draft_patch}" "${gpu_patch}" "${mmq_patch}"
    "${compact_patch}" "${prefill_patch}" "${lending_patch}" "${timings_patch}" ${sources})

  file(GLOB_RECURSE staged_files LIST_DIRECTORIES false RELATIVE "${staged}" "${staged}/*")
  foreach(path IN LISTS staged_files)
    if(NOT EXISTS "${source}/${path}" AND NOT IS_SYMLINK "${source}/${path}" AND NOT path IN_LIST added_files)
      file(REMOVE "${staged}/${path}")
    endif()
  endforeach()

  # Report the upstream revision even when the staged source is below a different repository.
  set(revision unknown)
  set(build_number 0)
  if(EXISTS "${source}/.git")
    execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse --short HEAD
      WORKING_DIRECTORY "${source}" RESULT_VARIABLE git_status
      OUTPUT_VARIABLE git_revision OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    execute_process(COMMAND "${GIT_EXECUTABLE}" rev-list --count HEAD
      WORKING_DIRECTORY "${source}" RESULT_VARIABLE count_status
      OUTPUT_VARIABLE git_count OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if(git_status STREQUAL "0" AND count_status STREQUAL "0")
      set(revision "${git_revision}")
      set(build_number "${git_count}")
    endif()
  endif()
  if(NOT DEFINED LLAMA_BUILD_COMMIT)
    set(LLAMA_BUILD_COMMIT "${revision}" PARENT_SCOPE)
  endif()
  if(NOT DEFINED LLAMA_BUILD_NUMBER)
    set(LLAMA_BUILD_NUMBER "${build_number}" PARENT_SCOPE)
  endif()

  set(${out} "${staged}" PARENT_SCOPE)
  set(${lending_out} ON PARENT_SCOPE)
endfunction()
