cmake_minimum_required(VERSION 3.22)

option(COMET_SKIP_VCPKG_TOOLCHAIN "Skip automatic vcpkg toolchain detection" OFF)
set(COMET_CUDA_NVCC_JOBS "2" CACHE STRING
    "Maximum number of concurrent nvcc compile jobs for ggml-cuda when using Ninja")
option(COMET_ENABLE_CEF_BROWSING "Enable CEF-backed browsing runtime support" OFF)
set(COMET_CEF_ROOT "" CACHE PATH "Path to an unpacked CEF binary distribution")
set(COMET_CEF_DOWNLOAD_URL "" CACHE STRING "Optional URL to a CEF binary distribution archive")

if(DEFINED VCPKG_INSTALLED_DIR AND DEFINED VCPKG_TARGET_TRIPLET)
  list(PREPEND CMAKE_PREFIX_PATH "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}")
  if(NOT DEFINED _VCPKG_INSTALLED_DIR)
    set(_VCPKG_INSTALLED_DIR "${VCPKG_INSTALLED_DIR}")
  endif()
endif()

if(NOT DEFINED CMAKE_DISABLE_FIND_PACKAGE_ICU)
  set(CMAKE_DISABLE_FIND_PACKAGE_ICU TRUE)
endif()

if(NOT COMET_SKIP_VCPKG_TOOLCHAIN AND NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  set(_comet_vcpkg_candidates
      "$ENV{VCPKG_ROOT}"
      "${CMAKE_CURRENT_SOURCE_DIR}/.tools/vcpkg"
      "/mnt/d/example/tools/vcpkg"
      "$ENV{HOME}/vcpkg")

  find_program(_comet_vcpkg_executable NAMES vcpkg)
  if(_comet_vcpkg_executable)
    get_filename_component(_comet_vcpkg_bin_dir "${_comet_vcpkg_executable}" DIRECTORY)
    get_filename_component(_comet_vcpkg_root_from_path "${_comet_vcpkg_bin_dir}" DIRECTORY)
    list(APPEND _comet_vcpkg_candidates "${_comet_vcpkg_root_from_path}")
  endif()

  foreach(_comet_vcpkg_root IN LISTS _comet_vcpkg_candidates)
    if(_comet_vcpkg_root AND EXISTS "${_comet_vcpkg_root}/scripts/buildsystems/vcpkg.cmake")
      set(
        CMAKE_TOOLCHAIN_FILE
        "${_comet_vcpkg_root}/scripts/buildsystems/vcpkg.cmake"
        CACHE STRING "Vcpkg toolchain file"
      )
      message(STATUS "Using vcpkg toolchain: ${CMAKE_TOOLCHAIN_FILE}")
      break()
    endif()
  endforeach()

  unset(_comet_vcpkg_candidates)
  unset(_comet_vcpkg_executable CACHE)
  unset(_comet_vcpkg_bin_dir)
  unset(_comet_vcpkg_root)
  unset(_comet_vcpkg_root_from_path)
endif()

project(
  comet-node
  VERSION 0.1.0
  LANGUAGES CXX
)

find_package(Threads REQUIRED)

function(comet_enable_strict_warnings target_name)
  if(MSVC)
    target_compile_options(${target_name} PRIVATE /W4)
  else()
    target_compile_options(${target_name} PRIVATE -Wall -Wextra -Wpedantic)
  endif()
endfunction()

include(FetchContent)
include(cmake/CometCEF.cmake)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

set(COMET_LLAMA_CPP_GIT_TAG "7c7d6ce5c7caad3714ad1cd37ef057dfe0f317d0" CACHE STRING
    "Pinned ggml-org/llama.cpp revision used for comet runtime binaries")
set(COMET_LLAMA_CPP_SOURCE_DIR "" CACHE PATH
    "Optional local llama.cpp source directory override for comet runtime binaries")

if(DEFINED BUILD_SHARED_LIBS)
  set(_comet_saved_build_shared_libs "${BUILD_SHARED_LIBS}")
  set(_comet_restore_build_shared_libs ON)
else()
  set(_comet_restore_build_shared_libs OFF)
endif()

set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build static llama.cpp for comet runtime binaries" FORCE)
set(LLAMA_BUILD_COMMON ON CACHE BOOL "" FORCE)
set(LLAMA_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_TOOLS ON CACHE BOOL "" FORCE)
set(LLAMA_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_SERVER ON CACHE BOOL "" FORCE)
set(LLAMA_OPENSSL OFF CACHE BOOL "" FORCE)
set(LLAMA_USE_SYSTEM_GGML OFF CACHE BOOL "" FORCE)
option(COMET_CUDA_NATIVE "Prefer native CUDA architectures for ggml-cuda builds" ON)
set(GGML_NATIVE ${COMET_CUDA_NATIVE} CACHE BOOL "" FORCE)
set(GGML_RPC ON CACHE BOOL "" FORCE)

if(NOT DEFINED CUDAToolkit_ROOT OR "${CUDAToolkit_ROOT}" STREQUAL "")
  set(_comet_cuda_root_candidates
      "$ENV{CUDA_TOOLKIT_ROOT_DIR}"
      "$ENV{CUDA_HOME}"
      "$ENV{CUDA_PATH}"
      "/usr/local/cuda-13.1"
      "/usr/local/cuda"
      "/usr/local/cuda-13.2"
      "/usr/local/cuda-13.0"
      "/usr/local/cuda-12.9"
      "/usr/local/cuda-12.8"
      "/usr/local/cuda-12.7"
      "/usr/local/cuda-12.6"
      "/usr/local/cuda-12.5"
      "/usr/local/cuda-12.4"
      "/usr/local/cuda-12.3"
      "/usr/local/cuda-12.2"
      "/usr/local/cuda-12.1"
      "/usr/local/cuda-12.0"
      "/usr/lib/nvidia-cuda-toolkit")

  find_program(_comet_nvcc_executable NAMES nvcc)
  if(_comet_nvcc_executable)
    get_filename_component(_comet_nvcc_bin_dir "${_comet_nvcc_executable}" DIRECTORY)
    get_filename_component(_comet_nvcc_root_from_path "${_comet_nvcc_bin_dir}" DIRECTORY)
    list(PREPEND _comet_cuda_root_candidates "${_comet_nvcc_root_from_path}")
  endif()

  foreach(_comet_cuda_root IN LISTS _comet_cuda_root_candidates)
    if(_comet_cuda_root AND EXISTS "${_comet_cuda_root}/include/cuda_runtime.h")
      set(CUDAToolkit_ROOT "${_comet_cuda_root}" CACHE PATH "Detected CUDA toolkit root")
      if(NOT DEFINED CMAKE_CUDA_COMPILER AND EXISTS "${_comet_cuda_root}/bin/nvcc")
        set(CMAKE_CUDA_COMPILER
            "${_comet_cuda_root}/bin/nvcc"
            CACHE FILEPATH "Detected CUDA compiler")
      endif()
      message(STATUS "Using detected CUDA toolkit: ${CUDAToolkit_ROOT}")
      break()
    endif()
  endforeach()

  unset(_comet_cuda_root_candidates)
  unset(_comet_nvcc_executable CACHE)
  unset(_comet_nvcc_bin_dir)
  unset(_comet_nvcc_root_from_path)
  unset(_comet_cuda_root)
endif()

set(_comet_cuda_available OFF)
if(DEFINED CUDAToolkit_ROOT AND EXISTS "${CUDAToolkit_ROOT}/include/cuda_runtime.h")
  set(_comet_cuda_available ON)
elseif(DEFINED CMAKE_CUDA_COMPILER)
  get_filename_component(_comet_cuda_bin_dir "${CMAKE_CUDA_COMPILER}" DIRECTORY)
  get_filename_component(_comet_cuda_root_from_compiler "${_comet_cuda_bin_dir}" DIRECTORY)
  if(EXISTS "${_comet_cuda_root_from_compiler}/include/cuda_runtime.h")
    set(_comet_cuda_available ON)
  endif()
endif()
if(NOT _comet_cuda_available)
  message(FATAL_ERROR
    "CUDA toolkit is required for comet-node builds. "
    "Provide CUDAToolkit_ROOT or CMAKE_CUDA_COMPILER so GGML_CUDA can be enabled.")
endif()
set(GGML_CUDA ON CACHE BOOL "" FORCE)
message(STATUS "Comet CUDA native architectures: ${COMET_CUDA_NATIVE}")

if(COMET_LLAMA_CPP_SOURCE_DIR AND EXISTS "${COMET_LLAMA_CPP_SOURCE_DIR}/CMakeLists.txt")
  FetchContent_Declare(
    llama_cpp
    SOURCE_DIR "${COMET_LLAMA_CPP_SOURCE_DIR}"
  )
else()
  FetchContent_Declare(
    llama_cpp
    GIT_REPOSITORY https://github.com/ggml-org/llama.cpp.git
    GIT_TAG ${COMET_LLAMA_CPP_GIT_TAG}
    GIT_SHALLOW TRUE
    GIT_PROGRESS TRUE
  )
endif()
FetchContent_MakeAvailable(llama_cpp)

if(TARGET ggml-cuda AND CMAKE_GENERATOR STREQUAL "Ninja")
  if(COMET_CUDA_NVCC_JOBS MATCHES "^[1-9][0-9]*$")
    set_property(GLOBAL APPEND PROPERTY JOB_POOLS "comet_cuda_pool=${COMET_CUDA_NVCC_JOBS}")
    set_property(TARGET ggml-cuda PROPERTY JOB_POOL_COMPILE comet_cuda_pool)
    message(STATUS "Using ggml-cuda compile pool size: ${COMET_CUDA_NVCC_JOBS}")
  else()
    message(WARNING
      "COMET_CUDA_NVCC_JOBS='${COMET_CUDA_NVCC_JOBS}' is not a positive integer; "
      "ggml-cuda will use the default global compile pool")
  endif()
endif()

if(_comet_restore_build_shared_libs)
  set(BUILD_SHARED_LIBS "${_comet_saved_build_shared_libs}" CACHE BOOL "Build shared libs" FORCE)
else()
  unset(BUILD_SHARED_LIBS CACHE)
endif()

find_package(unofficial-sqlite3 CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(unofficial-sodium CONFIG REQUIRED)
find_package(zstd CONFIG REQUIRED)
comet_configure_cef_support()

add_library(
  comet-common
  common/src/planning/compose_renderer.cpp
  common/src/security/crypto_utils.cpp
  common/src/state/demo_state.cpp
  common/src/planning/execution_plan.cpp
  common/src/importing/import_bundle.cpp
  common/src/runtime/infer_runtime_config.cpp
  common/src/runtime/model_adapter.cpp
  common/src/planning/planner.cpp
  common/src/planning/reconcile.cpp
  common/src/runtime/runtime_status.cpp
  common/src/state/auth_repository.cpp
  common/src/state/assignment_repository.cpp
  common/src/state/controller_settings_repository.cpp
  common/src/state/desired_state_repository.cpp
  common/src/state/desired_state_sqlite_codec.cpp
  common/src/state/desired_state_placement_resolver.cpp
  common/src/state/desired_state_v2_projector.cpp
  common/src/state/desired_state_v2_projector_support.cpp
  common/src/state/desired_state_v2_renderer.cpp
  common/src/state/desired_state_v2_validator.cpp
  common/src/state/disk_runtime_repository.cpp
  common/src/state/event_repository.cpp
  common/src/state/interaction_repository.cpp
  common/src/state/model_library_repository.cpp
  common/src/state/node_availability_repository.cpp
  common/src/state/observation_repository.cpp
  common/src/state/plane_repository.cpp
  common/src/state/registered_host_repository.cpp
  common/src/state/scheduler_repository.cpp
  common/src/state/sqlite_statement.cpp
  common/src/state/sqlite_store_schema.cpp
  common/src/state/sqlite_store_status_codec.cpp
  common/src/state/sqlite_store_support.cpp
  common/src/state/skills_factory_repository.cpp
  common/src/planning/scheduling_policy.cpp
  common/src/state/state_json_runtime_codecs.cpp
  common/src/state/state_json_settings_codecs.cpp
  common/src/state/state_json.cpp
  common/src/state/sqlite_store.cpp
)

target_include_directories(comet-common PUBLIC common/include)
target_link_libraries(
  comet-common
  PUBLIC
    nlohmann_json::nlohmann_json
    unofficial-sodium::sodium
    unofficial::sqlite3::sqlite3
)
comet_enable_strict_warnings(comet-common)

add_executable(
  comet-model-adapter-tests
  common/src/runtime/model_adapter_tests.cpp
)
target_include_directories(comet-model-adapter-tests PRIVATE common/include)
target_link_libraries(comet-model-adapter-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-model-adapter-tests)

add_executable(
  comet-state-v2-tests
  common/src/state/desired_state_v2_validator_tests.cpp
)
target_include_directories(comet-state-v2-tests PRIVATE common/include)
target_link_libraries(comet-state-v2-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-state-v2-tests)

add_executable(
  comet-state-v2-projector-tests
  common/src/state/desired_state_v2_projector_tests.cpp
)
target_include_directories(comet-state-v2-projector-tests PRIVATE common/include)
target_link_libraries(comet-state-v2-projector-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-state-v2-projector-tests)

add_executable(
  comet-compose-renderer-tests
  common/src/planning/compose_renderer_tests.cpp
)
target_include_directories(comet-compose-renderer-tests PRIVATE common/include)
target_link_libraries(comet-compose-renderer-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-compose-renderer-tests)

add_executable(
  comet-worker-group-topology-tests
  common/src/state/worker_group_topology_tests.cpp
)
target_include_directories(comet-worker-group-topology-tests PRIVATE common/include)
target_link_libraries(comet-worker-group-topology-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-worker-group-topology-tests)

add_executable(
  comet-plane-request-tests
  controller/src/plane/plane_desired_state_request_parser.cpp
  controller/src/plane/plane_desired_state_request_parser_tests.cpp
)
target_include_directories(comet-plane-request-tests PRIVATE common/include controller/include)
target_link_libraries(comet-plane-request-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-plane-request-tests)

add_executable(
  comet-model-library-tests
  controller/src/app/controller_composition_support.cpp
  controller/src/app/controller_request_context.cpp
  controller/src/app/controller_time_support.cpp
  controller/src/infra/controller_request_support.cpp
  controller/src/infra/controller_network_manager.cpp
  controller/src/model/model_conversion_service.cpp
  controller/src/model/model_library_node_placement.cpp
  controller/src/model/model_library_service.cpp
  controller/src/model/model_library_service_tests.cpp
  controller/src/model/model_library_support.cpp
  controller/src/observation/plane_observation_matcher.cpp
)
target_include_directories(comet-model-library-tests PRIVATE common/include controller/include)
target_link_libraries(comet-model-library-tests PRIVATE comet-common)
target_compile_definitions(
  comet-model-library-tests
  PRIVATE
    COMET_LLAMA_CPP_SOURCE_TREE="${llama_cpp_SOURCE_DIR}"
    COMET_LLAMA_CPP_RUNTIME_OUTPUT_DIR="${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
)
comet_enable_strict_warnings(comet-model-library-tests)

add_executable(
  comet-controller-apply-state-tests
  controller/src/bundle/bundle_cli_service.cpp
  controller/src/bundle/bundle_cli_service_tests.cpp
  controller/src/infra/controller_action.cpp
  controller/src/infra/controller_print_service.cpp
  controller/src/infra/controller_runtime_support_service.cpp
  controller/src/plane/desired_state_policy_service.cpp
  controller/src/plane/plane_realization_service.cpp
)
target_include_directories(
  comet-controller-apply-state-tests PRIVATE common/include controller/include)
target_link_libraries(comet-controller-apply-state-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-controller-apply-state-tests)

add_executable(
  comet-controller-plane-deletion-tests
  controller/src/host/host_assignment_reconciliation_service.cpp
  controller/src/plane/controller_state_service.cpp
  controller/src/plane/plane_deletion_support.cpp
  controller/src/plane/plane_service.cpp
  controller/src/plane/plane_deletion_support_tests.cpp
)
target_include_directories(
  comet-controller-plane-deletion-tests PRIVATE common/include controller/include)
target_link_libraries(comet-controller-plane-deletion-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-controller-plane-deletion-tests)

add_executable(
  comet-plane-skills-tests
  controller/src/app/controller_language_support.cpp
  controller/src/browsing/interaction_browsing_service.cpp
  controller/src/browsing/plane_browsing_service.cpp
  controller/src/infra/controller_network_manager.cpp
  controller/src/http/controller_http_transport.cpp
  controller/src/interaction/interaction_completion_policy_support.cpp
  controller/src/interaction/interaction_contract_responder.cpp
  controller/src/interaction/interaction_model_identity_builder.cpp
  controller/src/interaction/interaction_payload_builder.cpp
  controller/src/interaction/interaction_request_contract_support.cpp
  controller/src/interaction/interaction_request_identity_support.cpp
  controller/src/interaction/interaction_request_heuristics.cpp
  controller/src/interaction/interaction_replica_group_summary_builder.cpp
  controller/src/interaction/interaction_runtime_text_support.cpp
  controller/src/interaction/interaction_text_post_processor.cpp
  controller/src/interaction/interaction_upstream_event_parser.cpp
  controller/src/interaction/interaction_utf8_payload_sanitizer.cpp
  controller/src/interaction/interaction_service.cpp
  controller/src/plane/plane_dashboard_skills_summary_service.cpp
  controller/src/skills/plane_skill_contextual_resolver_service.cpp
  controller/src/skills/plane_skill_runtime_sync_service.cpp
  controller/src/skills/plane_skills_target_resolver.cpp
  controller/src/skills/plane_skills_service.cpp
  controller/src/skills/plane_skills_service_tests.cpp
)
target_include_directories(
  comet-plane-skills-tests PRIVATE common/include controller/include)
target_link_libraries(
  comet-plane-skills-tests PRIVATE comet-common Threads::Threads)
comet_enable_strict_warnings(comet-plane-skills-tests)

add_executable(
  comet-skills-factory-tests
  controller/src/infra/controller_action.cpp
  controller/src/http/controller_http_transport.cpp
  controller/src/infra/controller_network_manager.cpp
  controller/src/host/host_assignment_reconciliation_service.cpp
  controller/src/plane/plane_mutation_service.cpp
  controller/src/plane/controller_state_service.cpp
  controller/src/plane/plane_deletion_support.cpp
  controller/src/plane/plane_service.cpp
  controller/src/skills/plane_skill_contextual_resolver_service.cpp
  controller/src/skills/plane_skill_catalog_service.cpp
  controller/src/skills/plane_skill_runtime_sync_service.cpp
  controller/src/skills/plane_skills_target_resolver.cpp
  controller/src/skills/plane_skills_service.cpp
  controller/src/skills/skills_factory_service.cpp
  controller/src/skills/skills_factory_service_tests.cpp
)
target_include_directories(
  comet-skills-factory-tests PRIVATE common/include controller/include)
target_link_libraries(comet-skills-factory-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-skills-factory-tests)

add_executable(
  comet-dashboard-service-tests
  controller/src/browsing/plane_browsing_service.cpp
  controller/src/http/controller_http_transport.cpp
  controller/src/infra/controller_network_manager.cpp
  controller/src/infra/controller_runtime_support_service.cpp
  controller/src/host/host_assignment_reconciliation_service.cpp
  controller/src/observation/plane_observation_matcher.cpp
  controller/src/plane/dashboard_service.cpp
  controller/src/plane/plane_placement_payload_builder.cpp
  controller/src/plane/dashboard_service_tests.cpp
  controller/src/plane/plane_dashboard_skills_summary_service.cpp
  controller/src/read_model/state_aggregate_loader.cpp
  controller/src/scheduler/scheduler_domain_service.cpp
  controller/src/scheduler/scheduler_view_service.cpp
  controller/src/web/web_ui_service.cpp
)
target_include_directories(
  comet-dashboard-service-tests PRIVATE common/include controller/include)
target_link_libraries(
  comet-dashboard-service-tests PRIVATE comet-common Threads::Threads)
comet_enable_strict_warnings(comet-dashboard-service-tests)

add_executable(
  comet-plane-registry-tests
  controller/src/infra/controller_runtime_support_service.cpp
  controller/src/host/host_assignment_reconciliation_service.cpp
  controller/src/observation/plane_observation_matcher.cpp
  controller/src/plane/plane_placement_payload_builder.cpp
  controller/src/plane/plane_deletion_support.cpp
  controller/src/plane/plane_registry_query_support.cpp
  controller/src/plane/plane_registry_service.cpp
  controller/src/plane/plane_registry_service_tests.cpp)
target_include_directories(
  comet-plane-registry-tests PRIVATE common/include controller/include)
target_link_libraries(
  comet-plane-registry-tests PRIVATE comet-common Threads::Threads)
comet_enable_strict_warnings(comet-plane-registry-tests)

add_executable(
  comet-plane-observation-matcher-tests
  controller/src/observation/plane_observation_matcher.cpp
  controller/src/observation/plane_observation_matcher_tests.cpp
)
target_include_directories(
  comet-plane-observation-matcher-tests PRIVATE common/include controller/include)
target_link_libraries(comet-plane-observation-matcher-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-plane-observation-matcher-tests)

add_executable(
  comet-read-model-tests
  controller/src/observation/plane_observation_matcher.cpp
  controller/src/infra/controller_runtime_support_service.cpp
  controller/src/read_model/read_model_service.cpp
  controller/src/read_model/read_model_service_tests.cpp
)
target_include_directories(
  comet-read-model-tests PRIVATE common/include controller/include)
target_link_libraries(comet-read-model-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-read-model-tests)

add_executable(
  comet-auth-http-tests
  controller/src/auth/auth_http_service.cpp
  controller/src/auth/auth_http_service_tests.cpp
  controller/src/auth/auth_http_support.cpp
  controller/src/auth/auth_payload_service.cpp
  controller/src/auth/auth_support_service.cpp
  controller/src/app/controller_composition_support.cpp
  controller/src/app/controller_request_context.cpp
  controller/src/app/controller_time_support.cpp
  controller/src/infra/controller_network_manager.cpp
  controller/src/observation/plane_observation_matcher.cpp
)
target_include_directories(
  comet-auth-http-tests PRIVATE common/include controller/include)
target_link_libraries(
  comet-auth-http-tests PRIVATE comet-common Threads::Threads)
comet_enable_strict_warnings(comet-auth-http-tests)

add_executable(
  comet-host-registry-tests
  controller/src/host/host_registry_service.cpp
  controller/src/host/host_registry_service_tests.cpp
)
target_include_directories(
  comet-host-registry-tests PRIVATE common/include controller/include)
target_link_libraries(
  comet-host-registry-tests PRIVATE comet-common Threads::Threads)
comet_enable_strict_warnings(comet-host-registry-tests)

add_executable(
  comet-interaction-browsing-tests
  controller/src/browsing/interaction_browsing_service.cpp
  controller/src/browsing/plane_browsing_service.cpp
  controller/src/http/controller_http_transport.cpp
  controller/src/infra/controller_network_manager.cpp
  controller/src/browsing/interaction_browsing_service_tests.cpp
)
target_include_directories(
  comet-interaction-browsing-tests PRIVATE common/include controller/include)
target_link_libraries(
  comet-interaction-browsing-tests PRIVATE comet-common Threads::Threads)
comet_enable_strict_warnings(comet-interaction-browsing-tests)

add_executable(
  comet-interaction-request-heuristics-tests
  controller/src/interaction/interaction_request_heuristics.cpp
  controller/src/interaction/interaction_request_heuristics_tests.cpp
)
target_include_directories(
  comet-interaction-request-heuristics-tests PRIVATE common/include controller/include)
target_link_libraries(
  comet-interaction-request-heuristics-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-interaction-request-heuristics-tests)

add_executable(
  comet-interaction-completion-policy-support-tests
  controller/src/interaction/interaction_completion_policy_support.cpp
  controller/src/interaction/interaction_completion_policy_support_tests.cpp
  controller/src/interaction/interaction_request_heuristics.cpp
  controller/src/interaction/interaction_text_post_processor.cpp
)
target_include_directories(
  comet-interaction-completion-policy-support-tests PRIVATE common/include controller/include)
target_link_libraries(
  comet-interaction-completion-policy-support-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-interaction-completion-policy-support-tests)

add_executable(
  comet-interaction-request-contract-support-tests
  controller/src/interaction/interaction_request_contract_support.cpp
  controller/src/interaction/interaction_request_contract_support_tests.cpp
)
target_include_directories(
  comet-interaction-request-contract-support-tests PRIVATE common/include controller/include)
target_link_libraries(
  comet-interaction-request-contract-support-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-interaction-request-contract-support-tests)

add_executable(
  comet-interaction-request-identity-support-tests
  controller/src/interaction/interaction_request_identity_support.cpp
  controller/src/interaction/interaction_request_identity_support_tests.cpp
)
target_include_directories(
  comet-interaction-request-identity-support-tests PRIVATE common/include controller/include)
target_link_libraries(
  comet-interaction-request-identity-support-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-interaction-request-identity-support-tests)

add_executable(
  comet-interaction-model-identity-builder-tests
  controller/src/interaction/interaction_model_identity_builder.cpp
  controller/src/interaction/interaction_model_identity_builder_tests.cpp
  controller/src/interaction/interaction_request_contract_support.cpp
)
target_include_directories(
  comet-interaction-model-identity-builder-tests PRIVATE common/include controller/include)
target_link_libraries(
  comet-interaction-model-identity-builder-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-interaction-model-identity-builder-tests)

add_executable(
  comet-interaction-runtime-text-support-tests
  controller/src/interaction/interaction_runtime_text_support.cpp
  controller/src/interaction/interaction_runtime_text_support_tests.cpp
)
target_include_directories(
  comet-interaction-runtime-text-support-tests PRIVATE common/include controller/include)
target_link_libraries(
  comet-interaction-runtime-text-support-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-interaction-runtime-text-support-tests)

add_executable(
  comet-interaction-text-post-processor-tests
  controller/src/interaction/interaction_text_post_processor.cpp
  controller/src/interaction/interaction_text_post_processor_tests.cpp
)
target_include_directories(
  comet-interaction-text-post-processor-tests PRIVATE common/include controller/include)
target_link_libraries(
  comet-interaction-text-post-processor-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-interaction-text-post-processor-tests)

add_executable(
  comet-interaction-upstream-event-parser-tests
  controller/src/interaction/interaction_upstream_event_parser.cpp
  controller/src/interaction/interaction_upstream_event_parser_tests.cpp
)
target_include_directories(
  comet-interaction-upstream-event-parser-tests PRIVATE common/include controller/include)
target_link_libraries(
  comet-interaction-upstream-event-parser-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-interaction-upstream-event-parser-tests)

add_executable(
  comet-interaction-conversation-payload-builder-tests
  controller/src/interaction/interaction_conversation_payload_builder.cpp
  controller/src/interaction/interaction_conversation_payload_builder_tests.cpp
)
target_include_directories(
  comet-interaction-conversation-payload-builder-tests PRIVATE common/include controller/include)
target_link_libraries(
  comet-interaction-conversation-payload-builder-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-interaction-conversation-payload-builder-tests)

add_executable(
  comet-interaction-conversation-record-builder-tests
  controller/src/interaction/interaction_conversation_payload_builder.cpp
  controller/src/interaction/interaction_conversation_record_builder.cpp
  controller/src/interaction/interaction_conversation_record_builder_tests.cpp
)
target_include_directories(
  comet-interaction-conversation-record-builder-tests PRIVATE common/include controller/include)
target_link_libraries(
  comet-interaction-conversation-record-builder-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-interaction-conversation-record-builder-tests)

add_executable(
  comet-interaction-conversation-archive-service-tests
  controller/src/app/controller_time_support.cpp
  controller/src/interaction/interaction_conversation_archive_service.cpp
  controller/src/interaction/interaction_conversation_payload_builder.cpp
  controller/src/interaction/interaction_conversation_record_builder.cpp
  controller/src/interaction/interaction_conversation_archive_service_tests.cpp
)
target_include_directories(
  comet-interaction-conversation-archive-service-tests PRIVATE common/include controller/include)
target_link_libraries(
  comet-interaction-conversation-archive-service-tests PRIVATE comet-common)
if(TARGET zstd::libzstd_shared)
  target_link_libraries(
    comet-interaction-conversation-archive-service-tests PRIVATE zstd::libzstd_shared)
elseif(TARGET zstd::libzstd_static)
  target_link_libraries(
    comet-interaction-conversation-archive-service-tests PRIVATE zstd::libzstd_static)
endif()
comet_enable_strict_warnings(comet-interaction-conversation-archive-service-tests)

add_executable(
  comet-interaction-stream-http-error-response-builder-tests
  controller/src/app/controller_composition_support.cpp
  controller/src/app/controller_request_context.cpp
  controller/src/infra/controller_network_manager.cpp
  controller/src/interaction/interaction_completion_policy_support.cpp
  controller/src/interaction/interaction_contract_responder.cpp
  controller/src/interaction/interaction_request_identity_support.cpp
  controller/src/interaction/interaction_request_heuristics.cpp
  controller/src/interaction/interaction_stream_http_error_response_builder.cpp
  controller/src/interaction/interaction_stream_http_error_response_builder_tests.cpp
  controller/src/interaction/interaction_request_contract_support.cpp
  controller/src/interaction/interaction_text_post_processor.cpp
  controller/src/interaction/interaction_upstream_event_parser.cpp
  controller/src/observation/plane_observation_matcher.cpp
)
target_include_directories(
  comet-interaction-stream-http-error-response-builder-tests PRIVATE common/include controller/include)
target_link_libraries(
  comet-interaction-stream-http-error-response-builder-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-interaction-stream-http-error-response-builder-tests)

add_executable(
  comet-interaction-sse-frame-builder-tests
  controller/src/interaction/interaction_sse_frame_builder.cpp
  controller/src/interaction/interaction_sse_frame_builder_tests.cpp
)
target_include_directories(
  comet-interaction-sse-frame-builder-tests PRIVATE common/include controller/include)
target_link_libraries(
  comet-interaction-sse-frame-builder-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-interaction-sse-frame-builder-tests)

add_executable(
  comet-interaction-stream-http-request-preparation-service-tests
  controller/src/app/controller_composition_support.cpp
  controller/src/app/controller_request_context.cpp
  controller/src/app/controller_time_support.cpp
  controller/src/auth/auth_support_service.cpp
  controller/src/browsing/plane_browsing_service.cpp
  controller/src/http/controller_http_transport.cpp
  controller/src/infra/controller_network_manager.cpp
  controller/src/interaction/interaction_completion_policy_support.cpp
  controller/src/interaction/interaction_conversation_archive_service.cpp
  controller/src/interaction/interaction_conversation_payload_builder.cpp
  controller/src/interaction/interaction_conversation_record_builder.cpp
  controller/src/interaction/interaction_conversation_service.cpp
  controller/src/interaction/interaction_contract_responder.cpp
  controller/src/interaction/interaction_model_identity_builder.cpp
  controller/src/interaction/interaction_request_contract_support.cpp
  controller/src/interaction/interaction_request_identity_support.cpp
  controller/src/interaction/interaction_request_heuristics.cpp
  controller/src/interaction/interaction_replica_group_summary_builder.cpp
  controller/src/interaction/interaction_runtime_text_support.cpp
  controller/src/interaction/interaction_service.cpp
  controller/src/interaction/interaction_stream_http_error_response_builder.cpp
  controller/src/interaction/interaction_stream_http_request_preparation_service.cpp
  controller/src/interaction/interaction_stream_http_request_preparation_service_tests.cpp
  controller/src/interaction/interaction_text_post_processor.cpp
  controller/src/interaction/interaction_upstream_event_parser.cpp
  controller/src/observation/plane_observation_matcher.cpp
  controller/src/skills/plane_skill_contextual_resolver_service.cpp
  controller/src/skills/plane_skill_runtime_sync_service.cpp
  controller/src/skills/plane_skills_target_resolver.cpp
  controller/src/skills/plane_skills_service.cpp
)
target_include_directories(
  comet-interaction-stream-http-request-preparation-service-tests PRIVATE common/include controller/include)
target_link_libraries(
  comet-interaction-stream-http-request-preparation-service-tests PRIVATE comet-common)
if(TARGET zstd::libzstd_shared)
  target_link_libraries(
    comet-interaction-stream-http-request-preparation-service-tests PRIVATE zstd::libzstd_shared)
elseif(TARGET zstd::libzstd_static)
  target_link_libraries(
    comet-interaction-stream-http-request-preparation-service-tests PRIVATE zstd::libzstd_static)
endif()
comet_enable_strict_warnings(
  comet-interaction-stream-http-request-preparation-service-tests)

add_executable(
  comet-interaction-continuation-payload-builder-tests
  controller/src/interaction/interaction_continuation_payload_builder.cpp
  controller/src/interaction/interaction_continuation_payload_builder_tests.cpp
  controller/src/interaction/interaction_completion_policy_support.cpp
  controller/src/interaction/interaction_request_identity_support.cpp
  controller/src/interaction/interaction_request_heuristics.cpp
  controller/src/interaction/interaction_text_post_processor.cpp
  controller/src/interaction/interaction_upstream_event_parser.cpp
  controller/src/interaction/interaction_request_contract_support.cpp
)
target_include_directories(
  comet-interaction-continuation-payload-builder-tests PRIVATE common/include controller/include)
target_link_libraries(
  comet-interaction-continuation-payload-builder-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-interaction-continuation-payload-builder-tests)

add_executable(
  comet-interaction-http-support-tests
  controller/src/app/controller_language_support.cpp
  controller/src/app/controller_composition_support.cpp
  controller/src/app/controller_request_context.cpp
  controller/src/http/controller_http_transport.cpp
  controller/src/infra/controller_network_manager.cpp
  controller/src/infra/controller_runtime_support_service.cpp
  controller/src/interaction/interaction_continuation_payload_builder.cpp
  controller/src/interaction/interaction_http_support.cpp
  controller/src/interaction/interaction_model_identity_builder.cpp
  controller/src/interaction/interaction_payload_builder.cpp
  controller/src/interaction/interaction_replica_group_summary_builder.cpp
  controller/src/interaction/interaction_utf8_payload_sanitizer.cpp
  controller/src/interaction/interaction_http_support_tests.cpp
  controller/src/interaction/interaction_runtime_support_service.cpp
  controller/src/observation/plane_observation_matcher.cpp
  controller/src/plane/desired_state_policy_service.cpp
)
target_include_directories(
  comet-interaction-http-support-tests PRIVATE common/include controller/include)
target_link_libraries(
  comet-interaction-http-support-tests PRIVATE comet-common Threads::Threads)
comet_enable_strict_warnings(comet-interaction-http-support-tests)

add_executable(
  comet-interaction-replica-group-summary-builder-tests
  controller/src/interaction/interaction_replica_group_summary_builder.cpp
  controller/src/interaction/interaction_replica_group_summary_builder_tests.cpp
)
target_include_directories(
  comet-interaction-replica-group-summary-builder-tests PRIVATE common/include controller/include)
target_link_libraries(
  comet-interaction-replica-group-summary-builder-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-interaction-replica-group-summary-builder-tests)

add_executable(
  comet-interaction-utf8-payload-sanitizer-tests
  controller/src/interaction/interaction_utf8_payload_sanitizer.cpp
  controller/src/interaction/interaction_utf8_payload_sanitizer_tests.cpp
)
target_include_directories(
  comet-interaction-utf8-payload-sanitizer-tests PRIVATE common/include controller/include)
target_link_libraries(
  comet-interaction-utf8-payload-sanitizer-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-interaction-utf8-payload-sanitizer-tests)

add_library(
  comet-webgateway-runtime
  controller/src/http/controller_http_server_support.cpp
  controller/src/infra/controller_network_manager.cpp
  runtime/browsing/src/cef_browser_backend.cpp
  runtime/browsing/src/cef_support.cpp
  runtime/browsing/src/process_support.cpp
  runtime/browsing/src/browsing_server.cpp
)
target_include_directories(
  comet-webgateway-runtime PUBLIC common/include controller/include runtime/browsing/include)
target_link_libraries(
  comet-webgateway-runtime PRIVATE comet-common Threads::Threads)
if(COMET_WITH_CEF)
  target_link_libraries(comet-webgateway-runtime PRIVATE comet-cef comet-cef-wrapper)
  target_compile_definitions(
    comet-webgateway-runtime PRIVATE COMET_WITH_CEF=1 USING_CEF_SHARED=1)
endif()
comet_enable_strict_warnings(comet-webgateway-runtime)

add_executable(
  comet-webgateway-tests
  runtime/browsing/src/browsing_server_tests.cpp
)
target_include_directories(
  comet-webgateway-tests PRIVATE common/include controller/include runtime/browsing/include)
target_link_libraries(
  comet-webgateway-tests PRIVATE comet-webgateway-runtime comet-common Threads::Threads)
comet_enable_strict_warnings(comet-webgateway-tests)

add_executable(
  comet-hostd-local-state-tests
  hostd/src/app/hostd_command_support.cpp
  hostd/src/app/hostd_desired_state_path_support.cpp
  hostd/src/app/hostd_local_runtime_state_support.cpp
  hostd/src/app/hostd_local_state_path_support.cpp
  hostd/src/app/hostd_local_state_repository.cpp
  hostd/src/app/hostd_runtime_telemetry_support.cpp
  hostd/src/app/hostd_system_telemetry_collector.cpp
  hostd/src/app/hostd_local_state_support_tests.cpp
)
target_include_directories(comet-hostd-local-state-tests PRIVATE common/include hostd/include)
target_link_libraries(comet-hostd-local-state-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-hostd-local-state-tests)

add_executable(
  comet-hostd-command-support-tests
  hostd/src/app/hostd_command_support.cpp
  hostd/src/app/hostd_command_support_tests.cpp
)
target_include_directories(comet-hostd-command-support-tests PRIVATE common/include hostd/include)
target_link_libraries(comet-hostd-command-support-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-hostd-command-support-tests)

add_executable(
  comet-hostd-post-deploy-support-tests
  hostd/src/app/hostd_command_support.cpp
  hostd/src/app/hostd_local_state_path_support.cpp
  hostd/src/app/hostd_post_deploy_support.cpp
  hostd/src/app/hostd_repo_root_support.cpp
  hostd/src/app/hostd_post_deploy_support_tests.cpp
)
target_include_directories(comet-hostd-post-deploy-support-tests PRIVATE common/include hostd/include)
target_link_libraries(comet-hostd-post-deploy-support-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-hostd-post-deploy-support-tests)

add_executable(
  comet-hostd-disk-runtime-support-tests
  hostd/src/app/hostd_command_support.cpp
  hostd/src/app/hostd_desired_state_path_support.cpp
  hostd/src/app/hostd_disk_runtime_support.cpp
  hostd/src/app/hostd_file_support.cpp
  hostd/src/app/hostd_disk_runtime_support_tests.cpp
)
target_include_directories(
  comet-hostd-disk-runtime-support-tests PRIVATE common/include hostd/include)
target_link_libraries(comet-hostd-disk-runtime-support-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-hostd-disk-runtime-support-tests)

add_executable(
  comet-hostd-file-support-tests
  hostd/src/app/hostd_file_support.cpp
  hostd/src/app/hostd_file_support_tests.cpp
)
target_include_directories(comet-hostd-file-support-tests PRIVATE common/include hostd/include)
target_link_libraries(comet-hostd-file-support-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-hostd-file-support-tests)

add_executable(
  comet-hostd-desired-state-path-support-tests
  hostd/src/app/hostd_desired_state_path_support.cpp
  hostd/src/app/hostd_desired_state_path_support_tests.cpp
)
target_include_directories(
  comet-hostd-desired-state-path-support-tests PRIVATE common/include hostd/include)
target_link_libraries(comet-hostd-desired-state-path-support-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-hostd-desired-state-path-support-tests)

add_executable(
  comet-hostd-desired-state-display-support-tests
  hostd/src/app/hostd_command_support.cpp
  hostd/src/app/hostd_desired_state_display_support.cpp
  hostd/src/app/hostd_desired_state_path_support.cpp
  hostd/src/app/hostd_local_runtime_state_support.cpp
  hostd/src/app/hostd_local_state_path_support.cpp
  hostd/src/app/hostd_local_state_repository.cpp
  hostd/src/app/hostd_runtime_telemetry_support.cpp
  hostd/src/app/hostd_system_telemetry_collector.cpp
  hostd/src/app/hostd_desired_state_display_support_tests.cpp
)
target_include_directories(
  comet-hostd-desired-state-display-support-tests PRIVATE common/include hostd/include)
target_link_libraries(comet-hostd-desired-state-display-support-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-hostd-desired-state-display-support-tests)

add_executable(
  comet-hostd-desired-state-apply-plan-support-tests
  hostd/src/app/hostd_command_support.cpp
  hostd/src/app/hostd_compose_runtime_support.cpp
  hostd/src/app/hostd_desired_state_apply_plan_support.cpp
  hostd/src/app/hostd_desired_state_path_support.cpp
  hostd/src/app/hostd_disk_runtime_support.cpp
  hostd/src/app/hostd_file_support.cpp
  hostd/src/app/hostd_repo_root_support.cpp
  hostd/src/app/hostd_desired_state_apply_plan_support_tests.cpp
)
target_include_directories(
  comet-hostd-desired-state-apply-plan-support-tests PRIVATE common/include hostd/include)
target_link_libraries(
  comet-hostd-desired-state-apply-plan-support-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-hostd-desired-state-apply-plan-support-tests)

add_executable(
  comet-hostd-bootstrap-model-artifact-support-tests
  hostd/src/app/hostd_bootstrap_model_artifact_support.cpp
  hostd/src/app/hostd_desired_state_path_support.cpp
  hostd/src/app/hostd_bootstrap_model_artifact_support_tests.cpp
)
target_include_directories(
  comet-hostd-bootstrap-model-artifact-support-tests PRIVATE common/include hostd/include)
target_link_libraries(
  comet-hostd-bootstrap-model-artifact-support-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-hostd-bootstrap-model-artifact-support-tests)

add_executable(
  comet-hostd-bootstrap-active-model-support-tests
  hostd/src/app/hostd_bootstrap_active_model_support.cpp
  hostd/src/app/hostd_bootstrap_model_artifact_support.cpp
  hostd/src/app/hostd_desired_state_path_support.cpp
  hostd/src/app/hostd_file_support.cpp
  hostd/src/app/hostd_local_state_path_support.cpp
  hostd/src/app/hostd_local_state_repository.cpp
  hostd/src/app/hostd_bootstrap_active_model_support_tests.cpp
)
target_include_directories(
  comet-hostd-bootstrap-active-model-support-tests PRIVATE common/include hostd/include)
target_link_libraries(
  comet-hostd-bootstrap-active-model-support-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-hostd-bootstrap-active-model-support-tests)

add_executable(
  comet-hostd-bootstrap-transfer-support-tests
  hostd/src/app/hostd_bootstrap_transfer_support.cpp
  hostd/src/app/hostd_command_support.cpp
  hostd/src/app/hostd_observed_state_snapshot_builder.cpp
  hostd/src/app/hostd_desired_state_path_support.cpp
  hostd/src/app/hostd_file_support.cpp
  hostd/src/app/hostd_local_runtime_state_support.cpp
  hostd/src/app/hostd_local_state_path_support.cpp
  hostd/src/app/hostd_local_state_repository.cpp
  hostd/src/app/hostd_reporting_support.cpp
  hostd/src/app/hostd_runtime_telemetry_support.cpp
  hostd/src/app/hostd_system_telemetry_collector.cpp
  hostd/src/app/hostd_controller_transport_support.cpp
  hostd/src/app/hostd_bootstrap_transfer_support_tests.cpp
)
target_include_directories(
  comet-hostd-bootstrap-transfer-support-tests PRIVATE common/include hostd/include)
target_link_libraries(
  comet-hostd-bootstrap-transfer-support-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-hostd-bootstrap-transfer-support-tests)

add_executable(
  comet-hostd-bootstrap-model-support-factory-tests
  hostd/src/app/hostd_bootstrap_active_model_support.cpp
  hostd/src/app/hostd_bootstrap_model_artifact_support.cpp
  hostd/src/app/hostd_bootstrap_model_support.cpp
  hostd/src/app/hostd_bootstrap_model_support_factory.cpp
  hostd/src/app/hostd_bootstrap_transfer_support.cpp
  hostd/src/app/hostd_command_support.cpp
  hostd/src/app/hostd_observed_state_snapshot_builder.cpp
  hostd/src/app/hostd_desired_state_path_support.cpp
  hostd/src/app/hostd_file_support.cpp
  hostd/src/app/hostd_local_runtime_state_support.cpp
  hostd/src/app/hostd_local_state_path_support.cpp
  hostd/src/app/hostd_local_state_repository.cpp
  hostd/src/app/hostd_reporting_support.cpp
  hostd/src/app/hostd_runtime_telemetry_support.cpp
  hostd/src/app/hostd_system_telemetry_collector.cpp
  hostd/src/app/hostd_controller_transport_support.cpp
  hostd/src/app/hostd_bootstrap_model_support_factory_tests.cpp
)
target_include_directories(
  comet-hostd-bootstrap-model-support-factory-tests PRIVATE common/include hostd/include)
target_link_libraries(
  comet-hostd-bootstrap-model-support-factory-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-hostd-bootstrap-model-support-factory-tests)

add_executable(
  comet-hostd-desired-state-apply-support-tests
  hostd/src/app/hostd_bootstrap_active_model_support.cpp
  hostd/src/app/hostd_bootstrap_model_artifact_support.cpp
  hostd/src/app/hostd_bootstrap_model_support.cpp
  hostd/src/app/hostd_bootstrap_model_support_factory.cpp
  hostd/src/app/hostd_bootstrap_transfer_support.cpp
  hostd/src/app/hostd_command_support.cpp
  hostd/src/app/hostd_compose_runtime_support.cpp
  hostd/src/app/hostd_controller_transport_support.cpp
  hostd/src/app/hostd_desired_state_apply_plan_support.cpp
  hostd/src/app/hostd_desired_state_apply_support.cpp
  hostd/src/app/hostd_desired_state_display_support.cpp
  hostd/src/app/hostd_desired_state_path_support.cpp
  hostd/src/app/hostd_disk_runtime_support.cpp
  hostd/src/app/hostd_file_support.cpp
  hostd/src/app/hostd_local_runtime_state_support.cpp
  hostd/src/app/hostd_local_state_path_support.cpp
  hostd/src/app/hostd_local_state_repository.cpp
  hostd/src/app/hostd_observed_state_snapshot_builder.cpp
  hostd/src/app/hostd_post_deploy_support.cpp
  hostd/src/app/hostd_reporting_support.cpp
  hostd/src/app/hostd_repo_root_support.cpp
  hostd/src/app/hostd_runtime_telemetry_support.cpp
  hostd/src/app/hostd_system_telemetry_collector.cpp
  hostd/src/app/hostd_desired_state_apply_support_tests.cpp
)
target_include_directories(
  comet-hostd-desired-state-apply-support-tests PRIVATE common/include hostd/include)
target_link_libraries(
  comet-hostd-desired-state-apply-support-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-hostd-desired-state-apply-support-tests)

add_executable(
  comet-hostd-reporting-support-tests
  hostd/src/app/hostd_command_support.cpp
  hostd/src/app/hostd_controller_transport_support.cpp
  hostd/src/app/hostd_desired_state_path_support.cpp
  hostd/src/app/hostd_local_runtime_state_support.cpp
  hostd/src/app/hostd_local_state_path_support.cpp
  hostd/src/app/hostd_local_state_repository.cpp
  hostd/src/app/hostd_observed_state_snapshot_builder.cpp
  hostd/src/app/hostd_reporting_support.cpp
  hostd/src/app/hostd_runtime_telemetry_support.cpp
  hostd/src/app/hostd_system_telemetry_collector.cpp
  hostd/src/app/hostd_reporting_support_tests.cpp
)
target_include_directories(
  comet-hostd-reporting-support-tests PRIVATE common/include hostd/include)
target_link_libraries(comet-hostd-reporting-support-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-hostd-reporting-support-tests)

add_executable(
  comet-hostd-repo-root-support-tests
  hostd/src/app/hostd_repo_root_support.cpp
  hostd/src/app/hostd_repo_root_support_tests.cpp
)
target_include_directories(
  comet-hostd-repo-root-support-tests PRIVATE common/include hostd/include)
target_link_libraries(comet-hostd-repo-root-support-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-hostd-repo-root-support-tests)

add_executable(
  comet-hostd-assignment-lock-tests
  hostd/src/state_apply/hostd_assignment_lock.cpp
  hostd/src/state_apply/hostd_assignment_lock_tests.cpp
)
target_include_directories(comet-hostd-assignment-lock-tests PRIVATE common/include hostd/include)
target_link_libraries(comet-hostd-assignment-lock-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-hostd-assignment-lock-tests)

add_executable(
  comet-hostd-cli-request-resolution-support-tests
  hostd/src/cli/hostd_command_line.cpp
  hostd/src/cli/hostd_cli_request_resolution_support.cpp
  hostd/src/cli/hostd_cli_request_resolution_support_tests.cpp
)
target_include_directories(
  comet-hostd-cli-request-resolution-support-tests PRIVATE common/include hostd/include)
target_link_libraries(
  comet-hostd-cli-request-resolution-support-tests PRIVATE comet-common)
comet_enable_strict_warnings(comet-hostd-cli-request-resolution-support-tests)

add_executable(
  comet-controller
  controller/src/auth/auth_http_service.cpp
  controller/src/auth/auth_http_support.cpp
  controller/src/auth/auth_payload_service.cpp
  controller/src/auth/auth_support_service.cpp
  controller/src/host/host_assignment_reconciliation_service.cpp
  controller/src/observation/plane_observation_matcher.cpp
  controller/src/scheduler/assignment_orchestration_service.cpp
  controller/src/bundle/bundle_cli_service.cpp
  controller/src/bundle/bundle_http_service.cpp
  controller/src/app/controller_cli.cpp
  controller/src/infra/controller_action.cpp
  controller/src/app/controller_command_line.cpp
  controller/src/app/controller_component_factory.cpp
  controller/src/app/controller_component_defaults.cpp
  controller/src/app/controller_http_component_factory.cpp
  controller/src/app/controller_plane_component_factory.cpp
  controller/src/app/controller_read_model_component_factory.cpp
  controller/src/app/controller_scheduler_component_factory.cpp
  controller/src/app/controller_component_factory_support.cpp
  controller/src/app/controller_composition_support.cpp
  controller/src/app/controller_http_service_support.cpp
  controller/src/app/controller_plane_support.cpp
  controller/src/app/controller_read_model_support.cpp
  controller/src/app/controller_serve_support.cpp
  controller/src/app/controller_language_support.cpp
  controller/src/app/controller_request_context.cpp
  controller/src/app/controller_scheduler_service_factory.cpp
  controller/src/app/controller_time_support.cpp
  controller/src/infra/controller_event_service.cpp
  controller/src/infra/controller_health_service.cpp
  controller/src/infra/controller_print_service.cpp
  controller/src/infra/controller_request_support.cpp
  controller/src/infra/controller_runtime_support_service.cpp
  controller/src/plane/controller_state_service.cpp
  controller/src/plane/plane_deletion_support.cpp
  controller/src/http/controller_http_server.cpp
  controller/src/http/controller_http_route_handlers.cpp
  controller/src/http/controller_http_router.cpp
  controller/src/infra/controller_network_manager.cpp
  controller/src/http/controller_http_server_support.cpp
  controller/src/http/controller_http_transport.cpp
  controller/src/infra/controller_remote_client.cpp
  controller/src/plane/desired_state_policy_service.cpp
  controller/src/browsing/interaction_browsing_service.cpp
  controller/src/browsing/plane_browsing_service.cpp
  controller/src/plane/dashboard_service.cpp
  controller/src/plane/plane_placement_payload_builder.cpp
  controller/src/plane/plane_desired_state_request_parser.cpp
  controller/src/infra/controller_ui_service.cpp
  controller/src/host/host_registry_service.cpp
  controller/src/host/hostd_http_service.cpp
  controller/src/host/hostd_http_support.cpp
  controller/src/interaction/interaction_conversation_archive_service.cpp
  controller/src/interaction/interaction_continuation_payload_builder.cpp
  controller/src/interaction/interaction_conversation_payload_builder.cpp
  controller/src/interaction/interaction_conversation_record_builder.cpp
  controller/src/interaction/interaction_completion_policy_support.cpp
  controller/src/interaction/interaction_contract_responder.cpp
  controller/src/interaction/interaction_conversation_service.cpp
  controller/src/interaction/interaction_http_service.cpp
  controller/src/interaction/interaction_http_executor_factory.cpp
  controller/src/interaction/interaction_http_support.cpp
  controller/src/interaction/interaction_model_identity_builder.cpp
  controller/src/interaction/interaction_payload_builder.cpp
  controller/src/interaction/interaction_request_contract_support.cpp
  controller/src/interaction/interaction_request_identity_support.cpp
  controller/src/interaction/interaction_request_heuristics.cpp
  controller/src/interaction/interaction_replica_group_summary_builder.cpp
  controller/src/interaction/interaction_runtime_text_support.cpp
  controller/src/interaction/interaction_sse_frame_builder.cpp
  controller/src/interaction/interaction_stream_http_error_response_builder.cpp
  controller/src/interaction/interaction_stream_http_request_preparation_service.cpp
  controller/src/interaction/interaction_text_post_processor.cpp
  controller/src/interaction/interaction_upstream_event_parser.cpp
  controller/src/interaction/interaction_utf8_payload_sanitizer.cpp
  controller/src/interaction/interaction_runtime_support_service.cpp
  controller/src/interaction/interaction_service.cpp
  controller/src/model/model_library_http_service.cpp
  controller/src/model/model_library_http_support.cpp
  controller/src/model/model_conversion_service.cpp
  controller/src/model/model_library_node_placement.cpp
  controller/src/model/model_library_service.cpp
  controller/src/model/model_library_support.cpp
  controller/src/plane/plane_http_service.cpp
  controller/src/plane/plane_http_support.cpp
  controller/src/plane/plane_dashboard_skills_summary_service.cpp
  controller/src/plane/plane_lifecycle_support.cpp
  controller/src/plane/plane_mutation_service.cpp
  controller/src/plane/plane_realization_service.cpp
  controller/src/plane/plane_registry_query_support.cpp
  controller/src/plane/plane_registry_service.cpp
  controller/src/plane/plane_state_presentation_support.cpp
  controller/src/read_model/read_model_cli_service.cpp
  controller/src/read_model/read_model_http_service.cpp
  controller/src/read_model/read_model_http_support.cpp
  controller/src/read_model/read_model_service.cpp
  controller/src/app/remote_controller_cli_service.cpp
  controller/src/scheduler/scheduler_cli_service.cpp
  controller/src/scheduler/scheduler_domain_service.cpp
  controller/src/scheduler/scheduler_domain_support.cpp
  controller/src/scheduler/scheduler_execution_dependencies.cpp
  controller/src/scheduler/scheduler_execution_support.cpp
  controller/src/scheduler/scheduler_http_service.cpp
  controller/src/scheduler/scheduler_view_service.cpp
  controller/src/plane/plane_service.cpp
  controller/src/skills/plane_skill_contextual_resolver_service.cpp
  controller/src/skills/plane_skill_catalog_service.cpp
  controller/src/skills/plane_skill_runtime_sync_service.cpp
  controller/src/skills/plane_skills_target_resolver.cpp
  controller/src/skills/plane_skills_service.cpp
  controller/src/skills/skills_factory_http_service.cpp
  controller/src/skills/skills_factory_service.cpp
  controller/src/scheduler/scheduler_service.cpp
  controller/src/read_model/state_aggregate_loader.cpp
  controller/src/web/web_ui_service.cpp
  controller/src/app/controller_app.cpp
  controller/src/app/controller_composition_root.cpp
  controller/src/main.cpp
)
target_include_directories(comet-controller PRIVATE controller/include)
target_link_libraries(comet-controller PRIVATE comet-common)
if(TARGET zstd::libzstd_shared)
  target_link_libraries(comet-controller PRIVATE zstd::libzstd_shared)
elseif(TARGET zstd::libzstd_static)
  target_link_libraries(comet-controller PRIVATE zstd::libzstd_static)
endif()
target_compile_definitions(
  comet-controller
  PRIVATE
    COMET_LLAMA_CPP_SOURCE_TREE="${llama_cpp_SOURCE_DIR}"
    COMET_LLAMA_CPP_RUNTIME_OUTPUT_DIR="${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
)
if(TARGET llama-quantize)
  add_dependencies(comet-controller llama-quantize)
endif()
if(WIN32)
  target_link_libraries(comet-controller PRIVATE ws2_32)
endif()
comet_enable_strict_warnings(comet-controller)

add_executable(
  comet-hostd
  hostd/src/app/hostd_composition_root.cpp
  hostd/src/app/hostd_service_component_factory.cpp
  hostd/src/app/hostd_support_component_factory.cpp
  hostd/src/app/hostd_app_assignment_support.cpp
  hostd/src/app/hostd_app_controller_support.cpp
  hostd/src/app/hostd_app_observation_support.cpp
  hostd/src/app/hostd_bootstrap_active_model_support.cpp
  hostd/src/app/hostd_bootstrap_model_artifact_support.cpp
  hostd/src/app/hostd_bootstrap_model_support.cpp
  hostd/src/app/hostd_bootstrap_model_support_factory.cpp
  hostd/src/app/hostd_bootstrap_transfer_support.cpp
  hostd/src/app/hostd_command_support.cpp
  hostd/src/app/hostd_compose_runtime_support.cpp
  hostd/src/app/hostd_controller_transport_support.cpp
  hostd/src/app/hostd_desired_state_apply_plan_support.cpp
  hostd/src/app/hostd_desired_state_apply_support.cpp
  hostd/src/app/hostd_desired_state_display_support.cpp
  hostd/src/app/hostd_desired_state_path_support.cpp
  hostd/src/app/hostd_disk_runtime_support.cpp
  hostd/src/app/hostd_file_support.cpp
  hostd/src/app/hostd_local_runtime_state_support.cpp
  hostd/src/app/hostd_local_state_path_support.cpp
  hostd/src/app/hostd_local_state_repository.cpp
  hostd/src/app/hostd_observed_state_snapshot_builder.cpp
  hostd/src/app/hostd_post_deploy_support.cpp
  hostd/src/app/hostd_reporting_support.cpp
  hostd/src/app/hostd_repo_root_support.cpp
  hostd/src/app/hostd_runtime_telemetry_support.cpp
  hostd/src/app/hostd_system_telemetry_collector.cpp
  hostd/src/backend/hostd_backend_factory.cpp
  hostd/src/backend/http_hostd_backend.cpp
  hostd/src/backend/local_db_hostd_backend.cpp
  hostd/src/cli/hostd_cli_command_dispatcher.cpp
  hostd/src/cli/hostd_cli_request_resolution_support.cpp
  hostd/src/observation/hostd_observation_service.cpp
  hostd/src/state_apply/hostd_assignment_lock.cpp
  hostd/src/state_apply/hostd_assignment_service.cpp
  hostd/src/cli/hostd_cli.cpp
  hostd/src/cli/hostd_command_line.cpp
  hostd/src/config/node_config_loader.cpp
  hostd/src/main.cpp
  hostd/src/app/hostd_app.cpp
)
target_include_directories(comet-hostd PRIVATE hostd/include)
target_link_libraries(comet-hostd PRIVATE comet-common)
if(UNIX AND NOT APPLE)
  target_link_libraries(comet-hostd PRIVATE dl)
endif()
if(WIN32)
  target_link_libraries(comet-hostd PRIVATE ws2_32)
endif()
comet_enable_strict_warnings(comet-hostd)

add_executable(
  comet-node
  launcher/src/app/hostd_registration_service.cpp
  launcher/src/app/launcher_composition_root.cpp
  launcher/src/app/launcher_doctor_service.cpp
  launcher/src/cli/launcher_command_line.cpp
  launcher/src/config/generated_config_loader.cpp
  launcher/src/config/install_layout.cpp
  launcher/src/install/launcher_install_service.cpp
  launcher/src/platform/launcher_path_resolver.cpp
  launcher/src/platform/process_runner.cpp
  launcher/src/platform/signal_manager.cpp
  launcher/src/run/launcher_run_service.cpp
  launcher/src/main.cpp
  launcher/src/app/launcher_app.cpp
)
target_include_directories(comet-node PRIVATE launcher/include)
target_link_libraries(comet-node PRIVATE comet-common)
comet_enable_strict_warnings(comet-node)

if(NOT WIN32)
  add_executable(
    comet-devtool
    tools/devtool/src/http_client.cpp
    tools/devtool/src/main.cpp
  )
  target_include_directories(comet-devtool PRIVATE tools/devtool/include)
  target_link_libraries(
    comet-devtool
    PRIVATE
      nlohmann_json::nlohmann_json
      Threads::Threads
  )
  comet_enable_strict_warnings(comet-devtool)

  add_executable(
    comet-webgatewayd
    runtime/browsing/src/main.cpp
  )
  target_include_directories(
    comet-webgatewayd PRIVATE common/include controller/include runtime/browsing/include)
  target_link_libraries(
    comet-webgatewayd
    PRIVATE
      comet-webgateway-runtime
      comet-common
      Threads::Threads
  )
  if(COMET_WITH_CEF)
    target_compile_definitions(comet-webgatewayd PRIVATE COMET_WITH_CEF=1 USING_CEF_SHARED=1)
    set_target_properties(
      comet-webgatewayd
      PROPERTIES
        BUILD_RPATH "$ORIGIN"
        INSTALL_RPATH "$ORIGIN"
    )
    comet_stage_cef_runtime(comet-webgatewayd)
  endif()
  comet_enable_strict_warnings(comet-webgatewayd)

  add_executable(
    comet-skillsd
    controller/src/http/controller_http_server_support.cpp
    controller/src/infra/controller_network_manager.cpp
    runtime/skills/src/skills_server.cpp
    runtime/skills/src/skills_store.cpp
    runtime/skills/src/main.cpp
    common/src/runtime/runtime_status.cpp
    common/src/state/sqlite_statement.cpp
  )
  target_include_directories(
    comet-skillsd PRIVATE common/include controller/include runtime/skills/include)
  target_link_libraries(
    comet-skillsd
    PRIVATE
      nlohmann_json::nlohmann_json
      unofficial::sqlite3::sqlite3
  )
  comet_enable_strict_warnings(comet-skillsd)

  add_executable(
    comet-inferctl
    runtime/infer/src/app/infer_command_line.cpp
    runtime/infer/src/app/infer_cli_output_support.cpp
    runtime/infer/src/app/infer_model_cache_support.cpp
    runtime/infer/src/app/infer_status_support.cpp
    runtime/infer/src/http/local_http_server.cpp
    runtime/infer/src/platform/infer_signal_service.cpp
    runtime/infer/src/runtime/infer_control_support.cpp
    runtime/infer/src/runtime/infer_prewarm_support.cpp
    runtime/infer/src/runtime/infer_replica_support.cpp
    runtime/infer/src/runtime/llama_library_engine.cpp
    runtime/infer/src/runtime/llama_rpc_runtime.cpp
    runtime/infer/src/runtime/local_runtime.cpp
    runtime/infer/src/infer_app.cpp
    runtime/infer/src/main.cpp
    common/src/runtime/runtime_status.cpp
  )
  target_include_directories(comet-inferctl PRIVATE common/include runtime/infer/include)
  target_include_directories(
    comet-inferctl
    BEFORE PRIVATE
      "${llama_cpp_SOURCE_DIR}/include"
      "${llama_cpp_SOURCE_DIR}/ggml/include"
  )
  target_link_libraries(
    comet-inferctl
    PRIVATE
      comet-common
      llama
  )
  comet_enable_strict_warnings(comet-inferctl)

  add_executable(
    comet-workerd
    runtime/worker/src/worker_app.cpp
    runtime/worker/src/worker_config_loader.cpp
    runtime/worker/src/worker_engine_host.cpp
    runtime/worker/src/worker_model_resolver.cpp
    runtime/worker/src/worker_signal_service.cpp
    runtime/worker/src/worker_status_service.cpp
    # runtime/worker/src/llama_library_engine.cpp
    runtime/worker/src/main.cpp
    common/src/runtime/runtime_status.cpp
  )
  target_include_directories(comet-workerd PRIVATE common/include runtime/worker/include)
  # target_include_directories(
  #   comet-workerd
  #   BEFORE PRIVATE
  #     "${llama_cpp_SOURCE_DIR}/include"
  #     "${llama_cpp_SOURCE_DIR}/ggml/include"
  # )
  target_link_libraries(
    comet-workerd
    PRIVATE
      nlohmann_json::nlohmann_json
      # llama
  )
  comet_enable_strict_warnings(comet-workerd)
endif()
