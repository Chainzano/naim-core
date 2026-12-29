function(naim_enable_llama_moe_preflight source)
  set(common_header "${source}/common/common.h")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${common_header}")
  file(STRINGS "${common_header}" fit_api REGEX "^void common_moe_cache_fit[(]")
  if(NOT fit_api)
    # The TurboQuant fork does not have the MoE cache fitter.
    return()
  endif()

  find_package(Git REQUIRED)
  set(fit_source "tools/fit-params/fit-params.cpp")
  set(patch "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../runtime/infer/patches/llama-moe-preflight-b13710.patch")
  set(work "${CMAKE_CURRENT_BINARY_DIR}/naim-llama-moe-preflight")
  file(MAKE_DIRECTORY "${work}/tools/fit-params")
  file(READ "${source}/${fit_source}" contents)
  string(REPLACE "\r\n" "\n" contents "${contents}")
  file(WRITE "${work}/${fit_source}" "${contents}")

  # Apply the patch to a copy, including when the build uses a local source tree.
  file(READ "${patch}" contents)
  string(REPLACE "\r\n" "\n" contents "${contents}")
  file(WRITE "${work}/llama.patch" "${contents}")
  execute_process(
    COMMAND "${CMAKE_COMMAND}" -E env --unset=GIT_DIR --unset=GIT_WORK_TREE
      "GIT_CEILING_DIRECTORIES=${CMAKE_CURRENT_BINARY_DIR}"
      "${GIT_EXECUTABLE}" -c core.autocrlf=false apply --whitespace=error-all llama.patch
    WORKING_DIRECTORY "${work}"
    RESULT_VARIABLE result ERROR_VARIABLE error)
  if(NOT result STREQUAL "0")
    message(FATAL_ERROR "Cannot patch llama-fit-params for MoE cache preflight. Use the pinned llama.cpp revision.\n${error}")
  endif()

  set(fit_path "${CMAKE_CURRENT_BINARY_DIR}/naim-llama-fit-params.cpp")
  file(COPY_FILE "${work}/${fit_source}" "${fit_path}" ONLY_IF_DIFFERENT)
  set_property(TARGET llama-fit-params-impl PROPERTY SOURCES "${fit_path}")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${source}/${fit_source}" "${patch}")
endfunction()
