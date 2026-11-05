# NAIM test suite.
#
# Production code is NOT recompiled here: every test executable links the
# module libraries (naim-common, naim-controller-core, naim-hostd-core, ...)
# and compiles only its own *_tests.cpp sources. The combined naim-tests
# binary globs all in-tree *_tests.cpp files; the few tests that ship their
# own main() live in this directory (next to their dedicated executables).

if(NAIM_ENABLE_TESTS)
  enable_testing()

  # ---------------------------------------------------------------------------
  # Combined unit test binary: all in-tree *_tests.cpp + tests/main.cpp.
  # ---------------------------------------------------------------------------
  file(GLOB_RECURSE NAIM_TEST_MODULE_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_SOURCE_DIR}/common/src/*_tests.cpp"
    "${CMAKE_SOURCE_DIR}/controller/src/*_tests.cpp"
    "${CMAKE_SOURCE_DIR}/hostd/src/*_tests.cpp"
    "${CMAKE_SOURCE_DIR}/launcher/src/*_tests.cpp"
    "${CMAKE_SOURCE_DIR}/server-connector/src/*_tests.cpp"
    "${CMAKE_SOURCE_DIR}/runtime/browsing/src/*_tests.cpp"
    "${CMAKE_SOURCE_DIR}/runtime/knowledge/src/*_tests.cpp"
    "${CMAKE_SOURCE_DIR}/runtime/skills/src/*_tests.cpp"
    "${CMAKE_SOURCE_DIR}/runtime/interaction/src/*_tests.cpp"
    "${CMAKE_SOURCE_DIR}/runtime/infer/src/*_tests.cpp"
    "${CMAKE_SOURCE_DIR}/runtime/worker/src/*_tests.cpp"
  )
  add_executable(naim-tests main.cpp ${NAIM_TEST_MODULE_SOURCES})
  target_include_directories(
    naim-tests PRIVATE "${CMAKE_BINARY_DIR}/generated")
  target_link_libraries(
    naim-tests
    PRIVATE
      naim-common
      naim-controller-core
      naim-hostd-core
      naim-launcher-core
      naim-webgateway-runtime
      naim-knowledge-runtime
      naim-interaction-runtime
      naim-server-connector-core
      Boost::json
      CURL::libcurl
      nlohmann_json_schema_validator::validator
      RocksDB::rocksdb
      Threads::Threads
      nlohmann_json::nlohmann_json
      OpenSSL::Crypto
      ${NAIM_EXTRA_DEPENDS_LIB}
  )
  if(NAIM_ENABLE_LLAMA_RUNTIME)
    target_link_libraries(naim-tests PRIVATE naim-infer-runtime)
  else()
    # Without the llama runtime the prewarm/vLLM units are compiled straight
    # into the test binary (they do not use llama symbols).
    target_sources(
      naim-tests
      PRIVATE
        "${CMAKE_SOURCE_DIR}/runtime/infer/src/runtime/infer_prewarm_profile.cpp"
        "${CMAKE_SOURCE_DIR}/runtime/infer/src/runtime/vllm_launch_argument_builder.cpp"
    )
  endif()
  if(TARGET zstd::libzstd_shared)
    target_link_libraries(naim-tests PRIVATE zstd::libzstd_shared)
  elseif(TARGET zstd::libzstd_static)
    target_link_libraries(naim-tests PRIVATE zstd::libzstd_static)
  endif()
  if(WIN32)
    target_link_libraries(naim-tests PRIVATE ws2_32)
  endif()
  naim_enable_strict_warnings(naim-tests)

  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_test(NAME file-batch-small-stack
      COMMAND bash -c "ulimit -s 512 && exec \"$1\" file_batch_tests"
        naim-file-batch-stack "$<TARGET_FILE:naim-tests>")
  endif()

  # ---------------------------------------------------------------------------
  # Dedicated test executables
  # ---------------------------------------------------------------------------
  if(UNIX)
    add_executable(naim-transfer-benchmark EXCLUDE_FROM_ALL
      file_transfer_benchmark.cpp)
    target_link_libraries(
      naim-transfer-benchmark
      PRIVATE
        naim-common
        naim-launcher-core
        naim-hostd-core
        CURL::libcurl
        Threads::Threads
    )
  endif()

  add_executable(naim-prompt-budget-tests prompt_token_budget_tests.cpp)
  target_link_libraries(naim-prompt-budget-tests PRIVATE naim-common)
  naim_enable_strict_warnings(naim-prompt-budget-tests)
  add_test(NAME prompt-token-budget-inspection COMMAND naim-prompt-budget-tests)
  set_tests_properties(prompt-token-budget-inspection PROPERTIES TIMEOUT 30)

  add_executable(naim-provided-context-tests provided_context_policy_tests.cpp)
  target_link_libraries(naim-provided-context-tests PRIVATE naim-controller-core)
  naim_enable_strict_warnings(naim-provided-context-tests)
  add_test(NAME provided-context-policy COMMAND naim-provided-context-tests)
  set_tests_properties(provided-context-policy PROPERTIES TIMEOUT 30)

  add_executable(naim-mcp-keys-tests mcp_keys_tests.cpp)
  target_link_libraries(
    naim-mcp-keys-tests PRIVATE naim-common naim-controller-core Threads::Threads)
  naim_enable_strict_warnings(naim-mcp-keys-tests)
  add_test(NAME private-mcp-keys COMMAND naim-mcp-keys-tests)
  set_tests_properties(private-mcp-keys PROPERTIES TIMEOUT 60)

  add_executable(naim-email-notifications-tests email_notifications_tests.cpp)
  target_link_libraries(
    naim-email-notifications-tests
    PRIVATE naim-common naim-controller-core CURL::libcurl OpenSSL::Crypto)
  naim_enable_strict_warnings(naim-email-notifications-tests)
  add_test(NAME personal-email-notifications COMMAND naim-email-notifications-tests)

  add_executable(naim-skills-factory-storage-tests
    skills_factory_repository_tests.cpp)
  target_link_libraries(
    naim-skills-factory-storage-tests PRIVATE naim-common Threads::Threads)
  naim_enable_strict_warnings(naim-skills-factory-storage-tests)
  add_test(NAME canonical-skills-storage COMMAND naim-skills-factory-storage-tests)
  set_tests_properties(canonical-skills-storage PROPERTIES TIMEOUT 120)

  if(UNIX AND NAIM_ENABLE_LLAMA_RUNTIME AND TARGET naim-inferctl)
    # Links the real infer implementation, including ProxyHttpRequest.
    add_executable(naim-infer-http-proxy-tests
      infer_http_proxy_tests.cpp)
    target_link_libraries(
      naim-infer-http-proxy-tests PRIVATE naim-infer-runtime Threads::Threads)
    naim_enable_strict_warnings(naim-infer-http-proxy-tests)
    add_test(NAME infer-http-proxy-thinking-authority
      COMMAND naim-infer-http-proxy-tests)
    set_tests_properties(infer-http-proxy-thinking-authority PROPERTIES TIMEOUT 30)
  endif()

  if(NAIM_ENABLE_LLAMA_RUNTIME AND NAIM_ENABLE_VULKAN)
    add_executable(naim-vulkan-inference-tests vulkan_inference_tests.cpp)
    target_link_libraries(
      naim-vulkan-inference-tests
      PRIVATE naim-infer-runtime llama nlohmann_json::nlohmann_json)
    naim_enable_strict_warnings(naim-vulkan-inference-tests)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
      add_test(NAME vulkan-image-build-scope
        COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/vulkan_image_build_tests.py")
      set_tests_properties(vulkan-image-build-scope PROPERTIES TIMEOUT 30)
    endif()
    set(NAIM_VULKAN_TEST_MODEL "" CACHE FILEPATH
      "Local GGUF used for the optional Vulkan inference test")
    if(NAIM_VULKAN_TEST_MODEL)
      add_test(NAME vulkan-inference COMMAND naim-vulkan-inference-tests
        "${NAIM_VULKAN_TEST_MODEL}")
      set_tests_properties(vulkan-inference PROPERTIES TIMEOUT 120)
    endif()
  endif()

  add_executable(naim-task-delegation-tests task_delegation_tests.cpp)
  target_link_libraries(
    naim-task-delegation-tests
    PRIVATE
      naim-common
      naim-controller-core
      naim-server-connector-core
      CURL::libcurl
      Threads::Threads
  )
  naim_enable_strict_warnings(naim-task-delegation-tests)
  add_test(NAME secure-task-delegation COMMAND naim-task-delegation-tests)
  set_tests_properties(secure-task-delegation PROPERTIES TIMEOUT 30)
  if(UNIX)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
      add_test(NAME task-delegation-http
        COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/task_delegation_http_test.py"
          --controller $<TARGET_FILE:naim-controller>
          --connector $<TARGET_FILE:naim-server-connector>)
      set_tests_properties(task-delegation-http PROPERTIES TIMEOUT 120)
      add_test(NAME torch-backend-selection
        COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/torch_backend_installer_test.py")
      set_tests_properties(torch-backend-selection PROPERTIES TIMEOUT 30)
    endif()
  endif()

  if(UNIX AND NOT APPLE)
    add_executable(naim-model-device-admission-probe
      model_device_admission_probe.cpp)
    target_link_libraries(
      naim-model-device-admission-probe PRIVATE naim-common naim-hostd-core)
    naim_enable_strict_warnings(naim-model-device-admission-probe)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
      add_test(NAME model-device-admission COMMAND "${Python3_EXECUTABLE}" -I
        "${CMAKE_CURRENT_SOURCE_DIR}/model_device_admission_tests.py"
        "$<TARGET_FILE:naim-model-device-admission-probe>")
      set_tests_properties(model-device-admission PROPERTIES
        TIMEOUT 30 SKIP_RETURN_CODE 77)
    endif()
  endif()

  add_executable(naim-http-transport-probe controller_http_transport_probe.cpp)
  target_link_libraries(
    naim-http-transport-probe
    PRIVATE
      naim-common
      naim-controller-core
      naim-controller-http
      naim-hostd-core
      naim-interaction-runtime
      Threads::Threads
  )
  if(WIN32)
    target_link_libraries(naim-http-transport-probe PRIVATE ws2_32)
  endif()
  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_Interpreter_FOUND)
    if(UNIX)
      add_test(NAME runtime-security-installer COMMAND "${Python3_EXECUTABLE}" -I
        "${CMAKE_SOURCE_DIR}/scripts/install-runtime-security-tests.py")
      add_test(NAME runtime-parent-migration COMMAND "${Python3_EXECUTABLE}" -I
        "${CMAKE_SOURCE_DIR}/scripts/migrate-runtime-parents-tests.py")
      set_tests_properties(runtime-security-installer runtime-parent-migration
        PROPERTIES TIMEOUT 30)
    endif()
    if(TARGET naim-inferctl)
      add_test(NAME model-runtime-boot-control COMMAND "${Python3_EXECUTABLE}" -I
        "${CMAKE_CURRENT_SOURCE_DIR}/model_runtime_boot_control.py"
        "$<TARGET_FILE:naim-inferctl>")
      set_tests_properties(model-runtime-boot-control PROPERTIES TIMEOUT 20)
    endif()
    if(TARGET naim-interactiond)
      add_test(NAME interaction-required-auth-startup COMMAND "${Python3_EXECUTABLE}" -I
        "${CMAKE_CURRENT_SOURCE_DIR}/interaction_required_auth_startup.py"
        "$<TARGET_FILE:naim-interactiond>")
      set_tests_properties(interaction-required-auth-startup PROPERTIES TIMEOUT 10)
    endif()
    if(UNIX AND NOT APPLE)
      add_test(NAME unicode-runtime-artifacts COMMAND "${Python3_EXECUTABLE}" -I
        "${CMAKE_CURRENT_SOURCE_DIR}/unicode_runtime_artifact_tests.py")
      set_tests_properties(unicode-runtime-artifacts PROPERTIES TIMEOUT 120)
      add_test(NAME voice-model-gateway-auth COMMAND "${Python3_EXECUTABLE}" -I
        "${CMAKE_SOURCE_DIR}/runtime/voice-maker/test_gateway_auth.py")
      set_tests_properties(voice-model-gateway-auth PROPERTIES
        TIMEOUT 30 SKIP_RETURN_CODE 77)
      add_test(NAME voice-key-identities COMMAND "${Python3_EXECUTABLE}" -I
        "${CMAKE_CURRENT_SOURCE_DIR}/voice_key_identity_tests.py")
      set_tests_properties(voice-key-identities PROPERTIES
        TIMEOUT 15 SKIP_RETURN_CODE 77)
    endif()
    add_test(NAME voice-runtime-boundary COMMAND "${Python3_EXECUTABLE}" -I
      "${CMAKE_CURRENT_SOURCE_DIR}/voice_runtime_boundary_tests.py")
    set_tests_properties(voice-runtime-boundary PROPERTIES
      TIMEOUT 30 SKIP_RETURN_CODE 77)
    add_test(NAME prompt-token-budget-contract COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/prompt_token_budget_contract.py"
      "$<TARGET_FILE:naim-http-transport-probe>")
    set_tests_properties(prompt-token-budget-contract PROPERTIES TIMEOUT 60)
    add_test(NAME controller-buffered-http-framing COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/controller_http_transport_contract.py"
      "$<TARGET_FILE:naim-http-transport-probe>")
    set_tests_properties(controller-buffered-http-framing PROPERTIES TIMEOUT 60)
    add_test(NAME voice-service-private-routes COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/voice_service_route_contract.py"
      "$<TARGET_FILE:naim-http-transport-probe>")
    set_tests_properties(voice-service-private-routes PROPERTIES
      TIMEOUT 30 SKIP_RETURN_CODE 77)
  endif()
endif()
