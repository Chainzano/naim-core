# NAIM test suite.
#
# Production code is NOT recompiled here: every test executable links the
# module libraries (naim-common, naim-control, naim-api, naim-hostd-core, ...)
# and compiles only its own *_tests.cpp sources. The combined naim-tests
# binary globs all in-tree *_tests.cpp files; each globbed suite is registered
# as its own ctest test (the binary filters itself: `naim-tests <suite>`).
# The few tests that ship their own main() live in this directory (next to
# their dedicated executables).

if(NAIM_ENABLE_TESTS)
  # The installed Naim package: install it into a new prefix and build the
  # consumer project (tests/package) against it.
  # A list argument of add_test becomes several arguments: pass "|" instead.
  string(REPLACE ";" "|" naim_package_prefixes "${CMAKE_PREFIX_PATH}")
  add_test(NAME naim-package-consumer
    COMMAND "${CMAKE_COMMAND}"
      "-Dparent_build=${CMAKE_BINARY_DIR}"
      "-Dwork=${CMAKE_CURRENT_BINARY_DIR}/package-check"
      "-Dconsumer_source=${CMAKE_CURRENT_SOURCE_DIR}/package"
      "-Dversion=${PROJECT_VERSION}"
      "-Dgenerator=${CMAKE_GENERATOR}"
      "-Dcompiler=${CMAKE_CXX_COMPILER}"
      "-Dflags=${CMAKE_CXX_FLAGS}"
      "-Dplatform=${CMAKE_GENERATOR_PLATFORM}"
      "-Dtoolset=${CMAKE_GENERATOR_TOOLSET}"
      "-Dconfig=$<CONFIG>"
      "-Dctest=${CMAKE_CTEST_COMMAND}"
      "-Dprefixes=${naim_package_prefixes}"
      "-Dtoolchain=${CMAKE_TOOLCHAIN_FILE}"
      "-Dvcpkg_installed_dir=${VCPKG_INSTALLED_DIR}"
      "-Dvcpkg_triplet=${VCPKG_TARGET_TRIPLET}"
      "-Dpack_script=$<$<PLATFORM_ID:Linux>:${CMAKE_SOURCE_DIR}/scripts/release/pack-library.sh>"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/package/check_package.cmake")
  set_tests_properties(naim-package-consumer PROPERTIES TIMEOUT 900)
endif()

if(NAIM_ENABLE_TESTS AND WIN32)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  add_test(NAME connector-health COMMAND "${Python3_EXECUTABLE}" -I
    "${CMAKE_CURRENT_SOURCE_DIR}/connector_health.py" "$<TARGET_FILE:naim-server-connector>")
  set_tests_properties(connector-health PROPERTIES TIMEOUT 30)

  add_executable(naim-skills-factory-storage-tests skills_factory_repository_tests.cpp)
  target_link_libraries(naim-skills-factory-storage-tests PRIVATE naim-common Threads::Threads reproc++)
  naim_enable_strict_warnings(naim-skills-factory-storage-tests)
  add_test(NAME canonical-skills-storage COMMAND naim-skills-factory-storage-tests)
  set_tests_properties(canonical-skills-storage PROPERTIES TIMEOUT 120)

  add_executable(naim-windows-process-test windows_process_test.cpp)
  target_link_libraries(naim-windows-process-test PRIVATE naim-webgateway-runtime)
  naim_enable_strict_warnings(naim-windows-process-test)
  add_test(NAME windows-process COMMAND naim-windows-process-test)
  set_tests_properties(windows-process PROPERTIES TIMEOUT 30)

  add_executable(naim-windows-core-tests
    windows_core_tests.cpp
    ../common/src/planning/compose_renderer_tests.cpp
    ../hostd/src/agent/node_lock_tests.cpp
    ../hostd/src/app/hostd_file_support_tests.cpp
    ../hostd/src/state_apply/hostd_assignment_lock_tests.cpp)
  target_link_libraries(naim-windows-core-tests PRIVATE naim-hostd-core)
  naim_enable_strict_warnings(naim-windows-core-tests)
  foreach(suite IN ITEMS compose_renderer node_lock hostd_assignment_lock hostd_file_support)
    add_test(NAME "${suite}_tests" COMMAND naim-windows-core-tests "${suite}")
    set_tests_properties("${suite}_tests" PROPERTIES TIMEOUT 30)
  endforeach()
endif()

# The combined suite includes POSIX runtime and deployment fixtures.
if(NAIM_ENABLE_TESTS AND NOT WIN32)
  add_executable(naim-managed-operations-fixture managed_operations_fixture.cpp)
  target_link_libraries(naim-managed-operations-fixture PRIVATE naim-common)
  naim_enable_strict_warnings(naim-managed-operations-fixture)
  # The control node and the node agent of the library as processes. They are
  # only for tests: no package and no image has them.
  add_executable(naim-control-server-fixture control_server_fixture.cpp)
  target_link_libraries(naim-control-server-fixture PRIVATE naim-api)
  naim_enable_strict_warnings(naim-control-server-fixture)
  add_executable(naim-node-assignment-fixture node_assignment_fixture.cpp)
  target_link_libraries(naim-node-assignment-fixture PRIVATE naim-hostd-core)
  naim_enable_strict_warnings(naim-node-assignment-fixture)
  # enable_testing() is called at the root CMakeLists.txt.

  # ---------------------------------------------------------------------------
  # Combined unit test binary: all in-tree *_tests.cpp + tests/main.cpp.
  # ---------------------------------------------------------------------------
  file(GLOB_RECURSE NAIM_TEST_MODULE_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_SOURCE_DIR}/common/src/*_tests.cpp"
    "${CMAKE_SOURCE_DIR}/http/src/*_tests.cpp"
    "${CMAKE_SOURCE_DIR}/control/src/*_tests.cpp"
    "${CMAKE_SOURCE_DIR}/operations/src/*_tests.cpp"
    "${CMAKE_SOURCE_DIR}/client/src/*_tests.cpp"
    "${CMAKE_SOURCE_DIR}/api/src/*_tests.cpp"
    "${CMAKE_SOURCE_DIR}/hostd/src/*_tests.cpp"
    "${CMAKE_SOURCE_DIR}/launcher/src/*_tests.cpp"
    "${CMAKE_SOURCE_DIR}/server-connector/src/*_tests.cpp"
    "${CMAKE_SOURCE_DIR}/runtime/browsing/src/*_tests.cpp"
    "${CMAKE_SOURCE_DIR}/runtime/knowledge/src/*_tests.cpp"
    "${CMAKE_SOURCE_DIR}/runtime/skills/src/*_tests.cpp"
    "${CMAKE_SOURCE_DIR}/runtime/interaction/src/*_tests.cpp"
    "${CMAKE_SOURCE_DIR}/runtime/office/src/*_tests.cpp"
    "${CMAKE_SOURCE_DIR}/runtime/infer/src/*_tests.cpp"
    "${CMAKE_SOURCE_DIR}/runtime/worker/src/*_tests.cpp"
  )
  add_executable(naim-tests
    main.cpp client_test_tls_server.cpp training_route_test_client.cpp
    ${NAIM_TEST_MODULE_SOURCES})
  # The test cannot use __FILE__: CCACHE_BASEDIR makes it a relative path.
  set(naim_training_routes_test
    "${CMAKE_SOURCE_DIR}/api/src/training/training_routes_characterization")
  set_source_files_properties("${naim_training_routes_test}_tests.cpp" PROPERTIES
    COMPILE_DEFINITIONS
      "NAIM_TRAINING_ROUTES_GOLDEN_FILE=\"${naim_training_routes_test}.golden.json\"")
  set(naim_runtime_proxy_test
    "${CMAKE_SOURCE_DIR}/api/src/server/runtime_proxy_characterization")
  set_source_files_properties("${naim_runtime_proxy_test}_tests.cpp" PROPERTIES
    COMPILE_DEFINITIONS
      "NAIM_RUNTIME_PROXY_GOLDEN_FILE=\"${naim_runtime_proxy_test}.golden.json\"")
  set_property(SOURCE "${CMAKE_SOURCE_DIR}/api/src/http/route_lists_tests.cpp" PROPERTY
    COMPILE_DEFINITIONS
      "NAIM_API_SOURCE_DIR=\"${CMAKE_SOURCE_DIR}/api/src\"")
  set_source_files_properties("${CMAKE_SOURCE_DIR}/operations/src/route_table_tests.cpp" PROPERTIES
    COMPILE_DEFINITIONS
      "NAIM_API_ROUTES_GOLDEN_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/api_routes/golden\"")
  set_property(SOURCE "${CMAKE_SOURCE_DIR}/operations/src/route_table_tests.cpp" APPEND PROPERTY
    COMPILE_DEFINITIONS "NAIM_API_ROUTES_FILE=\"${CMAKE_SOURCE_DIR}/operations/routes.json\"")
  set_source_files_properties(
    "${CMAKE_SOURCE_DIR}/control/src/plane/plane_schema_tests.cpp"
    "${CMAKE_SOURCE_DIR}/api/src/server/contracts_file_tests.cpp"
    "${CMAKE_SOURCE_DIR}/launcher/src/install/node_security_files_tests.cpp"
    PROPERTIES COMPILE_DEFINITIONS "NAIM_SOURCE_DIR=\"${CMAKE_SOURCE_DIR}\"")
  set_source_files_properties("${CMAKE_SOURCE_DIR}/client/src/client_tests.cpp" PROPERTIES
    COMPILE_DEFINITIONS "NAIM_API_ROUTES_FILE=\"${CMAKE_SOURCE_DIR}/operations/routes.json\"")
  target_include_directories(
    naim-tests
    PRIVATE
      "${CMAKE_BINARY_DIR}/generated"
      # Shared test support headers (plane_tools_test_support.h).
      "${CMAKE_CURRENT_SOURCE_DIR}")
  target_link_libraries(
    naim-tests
    PRIVATE
      naim-common
      naim-http
      naim-api
      naim-client
      naim-operations
      naim-control
      naim-hostd-core
      naim-launcher-core
      naim-webgateway-runtime
      naim-knowledge-runtime
      naim-interaction-runtime
      naim-office-runtime
      naim-server-connector-core
      Boost::json
      CURL::libcurl
      nlohmann_json_schema_validator::validator
      RocksDB::rocksdb
      Threads::Threads
      nlohmann_json::nlohmann_json
      OpenSSL::Crypto
      OpenSSL::SSL
      ${NAIM_EXTRA_DEPENDS_LIB}
  )
  # The plane link relay is not in naim-infer-runtime (it is the separate
  # program naim-plane-link), so the tests always compile it.
  target_sources(naim-tests PRIVATE
    "${CMAKE_SOURCE_DIR}/runtime/infer/src/runtime/plane_link_relay.cpp")
  if(NAIM_ENABLE_LLAMA_RUNTIME)
    target_link_libraries(naim-tests PRIVATE naim-infer-runtime)
  else()
    # Without the llama runtime the prewarm, replica and vLLM units are compiled
    # straight into the test binary (they do not use llama symbols).
    target_include_directories(naim-tests PRIVATE
      "${CMAKE_SOURCE_DIR}/runtime/infer/include")
    target_sources(
      naim-tests
      PRIVATE
        "${CMAKE_SOURCE_DIR}/runtime/infer/src/runtime/gpu_memory_preflight.cpp"
        "${CMAKE_SOURCE_DIR}/runtime/infer/src/runtime/llama_prefill_batch.cpp"
        "${CMAKE_SOURCE_DIR}/runtime/infer/src/runtime/infer_control_support.cpp"
        "${CMAKE_SOURCE_DIR}/runtime/infer/src/runtime/infer_prewarm_profile.cpp"
        "${CMAKE_SOURCE_DIR}/runtime/infer/src/runtime/infer_replica_support.cpp"
        "${CMAKE_SOURCE_DIR}/runtime/infer/src/runtime/llama_prompt_cache_policy.cpp"
        "${CMAKE_SOURCE_DIR}/runtime/infer/src/runtime/llama_server_launch.cpp"
        "${CMAKE_SOURCE_DIR}/runtime/infer/src/runtime/replica_affinity_router.cpp"
        "${CMAKE_SOURCE_DIR}/runtime/infer/src/runtime/vllm_launch_argument_builder.cpp"
    )
  endif()
  if(TARGET zstd::libzstd_shared)
    target_link_libraries(naim-tests PRIVATE zstd::libzstd_shared)
  elseif(TARGET zstd::libzstd_static)
    target_link_libraries(naim-tests PRIVATE zstd::libzstd_static)
  endif()
  naim_enable_strict_warnings(naim-tests)

  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_test(NAME file-batch-small-stack
      COMMAND bash -c "ulimit -s 512 && exec \"$1\" file_batch_tests"
        naim-file-batch-stack "$<TARGET_FILE:naim-tests>")
  endif()

  # ---------------------------------------------------------------------------
  # Per-suite ctest entries: `naim-tests <suite>` runs a single suite (the
  # named_tests dispatch in tests/main.cpp), so every *_tests.cpp compiles into
  # the combined binary but still runs as its own ctest test.
  # ---------------------------------------------------------------------------
  set(NAIM_TEST_SUITE_NAMES)
  foreach(test_source IN LISTS NAIM_TEST_MODULE_SOURCES)
    get_filename_component(suite_name "${test_source}" NAME_WE)
    list(APPEND NAIM_TEST_SUITE_NAMES "${suite_name}")
    # knowledge_client_sync_access_tests.cpp ships two suites.
    if(suite_name STREQUAL "knowledge_client_sync_access_tests")
      list(APPEND NAIM_TEST_SUITE_NAMES "knowledge_client_sync_version_tests")
    endif()
  endforeach()
  foreach(suite_name IN LISTS NAIM_TEST_SUITE_NAMES)
    add_test(NAME "${suite_name}" COMMAND naim-tests "${suite_name}")
    set_tests_properties("${suite_name}" PROPERTIES TIMEOUT 120)
  endforeach()
  set_tests_properties(hostd_training_runtime_command_support_tests PROPERTIES
    ENVIRONMENT "NAIM_NODE_ASSIGNMENT_FIXTURE=$<TARGET_FILE:naim-node-assignment-fixture>")
  add_dependencies(naim-tests naim-node-assignment-fixture)
  # It compares about 200000 planes.
  set_tests_properties(plane_schema_tests PROPERTIES TIMEOUT 300)

  # ---------------------------------------------------------------------------
  # Genuinely separate binaries: the transfer benchmark,
  # helper probes for the Python contract tests, and the dedicated tests
  # that cannot join the combined binary (self-reexecuting storage test,
  # llama/vulkan-conditional tests). Every other *_tests.cpp is a suite of
  # naim-tests, registered per-suite above.
  # ---------------------------------------------------------------------------
  if(UNIX)
    add_executable(naim-interaction-dispatch-benchmark EXCLUDE_FROM_ALL
      interaction_dispatch_benchmark.cpp)
    target_include_directories(naim-interaction-dispatch-benchmark PRIVATE
      "${CMAKE_SOURCE_DIR}/control/include")
    target_link_libraries(naim-interaction-dispatch-benchmark PRIVATE
      nlohmann_json::nlohmann_json CURL::libcurl Threads::Threads)
    add_executable(naim-llama-prefill-benchmark
      llama_prefill_benchmark.cpp)
    target_link_libraries(naim-llama-prefill-benchmark PRIVATE
      CURL::libcurl nlohmann_json::nlohmann_json Threads::Threads)
    target_compile_definitions(naim-llama-prefill-benchmark PRIVATE
      "NAIM_SOURCE_DIR=\"${CMAKE_SOURCE_DIR}\"")
    if(NAIM_ENABLE_LLAMA_RUNTIME)
      target_link_libraries(naim-llama-prefill-benchmark PRIVATE naim-infer-runtime)
    else()
      # The launch path does not use llama symbols, so the CPU test build
      # compiles it straight into the benchmark like the other infer units.
      target_include_directories(naim-llama-prefill-benchmark PRIVATE
        "${CMAKE_SOURCE_DIR}/runtime/infer/include"
        "${CMAKE_SOURCE_DIR}/common/include")
      target_sources(naim-llama-prefill-benchmark PRIVATE
        "${CMAKE_SOURCE_DIR}/runtime/infer/src/runtime/llama_server_launch.cpp"
        "${CMAKE_SOURCE_DIR}/runtime/infer/src/runtime/llama_prompt_cache_policy.cpp"
        "${CMAKE_SOURCE_DIR}/runtime/infer/src/runtime/llama_prefill_batch.cpp"
        "${CMAKE_SOURCE_DIR}/runtime/infer/src/runtime/gpu_memory_preflight.cpp"
        "${CMAKE_SOURCE_DIR}/runtime/infer/src/runtime/replica_affinity_router.cpp")
      target_link_libraries(naim-llama-prefill-benchmark PRIVATE naim-common)
    endif()
    naim_enable_strict_warnings(naim-llama-prefill-benchmark)
    add_test(NAME llama-prefill-benchmark
      COMMAND naim-llama-prefill-benchmark)
    set_tests_properties(llama-prefill-benchmark PROPERTIES TIMEOUT 1200 SKIP_RETURN_CODE 77)
    add_executable(naim-transfer-benchmark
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

  if(UNIX)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
      add_dependencies(naim-tests naim-transfer-benchmark)
      add_test(NAME transfer-batch-contract
        COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/file_transfer_benchmark_test.py"
          $<TARGET_FILE:naim-transfer-benchmark>)
      set_tests_properties(transfer-batch-contract PROPERTIES TIMEOUT 150)
      add_test(NAME task-delegation-http
        COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/task_delegation_http_test.py"
          --controller $<TARGET_FILE:naim-control-server-fixture>
          --connector $<TARGET_FILE:naim-server-connector>)
      set_tests_properties(task-delegation-http PROPERTIES TIMEOUT 120)
    # The live ~10-node delegation-network smoke test is opt-in: it spawns
    # ~10 controller processes + ~10 model services (TIMEOUT 900).
    option(NAIM_DELEGATION_NETWORK_SMOKE
      "Enable the live delegation-network smoke test" OFF)
    if(NAIM_DELEGATION_NETWORK_SMOKE)
      add_test(NAME delegation-network-smoke
        COMMAND ${Python3_EXECUTABLE}
          "${CMAKE_CURRENT_SOURCE_DIR}/delegation_network_smoke_test.py"
          --controller $<TARGET_FILE:naim-control-server-fixture>)
      set_tests_properties(delegation-network-smoke PROPERTIES TIMEOUT 900)
    endif()
      foreach(group IN ITEMS
          auth interaction keys knowledge library mesh nodes office planes system
          training)
        add_test(NAME "api-routes-${group}"
          COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_CURRENT_SOURCE_DIR}/api_routes/api_routes_characterization.py"
            --controller $<TARGET_FILE:naim-control-server-fixture>
            --group "${group}")
        add_test(NAME "session-parity-${group}"
          COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_CURRENT_SOURCE_DIR}/api_routes/session_parity.py"
            --controller $<TARGET_FILE:naim-control-server-fixture>
            --group "${group}")
        set_tests_properties("api-routes-${group}" "session-parity-${group}" PROPERTIES TIMEOUT 300)
      endforeach()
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
      naim-api
      naim-control
      naim-hostd-core
      naim-interaction-runtime
      naim-office-runtime
      Threads::Threads
  )
  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_Interpreter_FOUND)
    if(Python3_VERSION VERSION_GREATER_EQUAL "3.9")
      add_test(NAME offline-peer-image COMMAND "${Python3_EXECUTABLE}" -I
        "${CMAKE_SOURCE_DIR}/scripts/release/verify-peer-image-tests.py")
      set_tests_properties(offline-peer-image PROPERTIES TIMEOUT 60)
    endif()
    add_test(NAME training-group-runtime COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/../runtime/training/group_tests.py")
    set_tests_properties(training-group-runtime PROPERTIES TIMEOUT 100)
    add_test(NAME lora-pair-contract COMMAND "${Python3_EXECUTABLE}" -B
      "${CMAKE_CURRENT_SOURCE_DIR}/../runtime/training/lora_pair_tests.py")
    add_test(NAME interaction-dispatch-http COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/interaction_dispatch_http_contract.py"
      "$<TARGET_FILE:naim-http-transport-probe>")
    set_tests_properties(interaction-dispatch-http PROPERTIES TIMEOUT 30)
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
