
if(DEFINED TESTS_SUPPORT)
  return()
else()
  set(TESTS_SUPPORT 1)
endif()

if (NAIM_ENABLE_TESTS)
  if(UNIX)
    add_executable(naim-interaction-dispatch-benchmark EXCLUDE_FROM_ALL
      tests/interaction_dispatch_benchmark.cpp)
    target_include_directories(naim-interaction-dispatch-benchmark PRIVATE controller/include)
    target_link_libraries(naim-interaction-dispatch-benchmark PRIVATE
      nlohmann_json::nlohmann_json CURL::libcurl Threads::Threads)
    add_executable(naim-transfer-benchmark EXCLUDE_FROM_ALL
      tests/file_transfer_benchmark.cpp
      launcher/src/run/hostd_peer_service.cpp
      hostd/src/backend/http_hostd_backend.cpp
      hostd/src/app/hostd_controller_transport_support.cpp)
    target_compile_definitions(naim-transfer-benchmark PRIVATE NAIM_HOSTD_PEER_SERVICE_TESTING)
    target_include_directories(naim-transfer-benchmark PRIVATE launcher/include hostd/include)
    target_link_libraries(naim-transfer-benchmark PRIVATE naim-common CURL::libcurl Threads::Threads)
  endif()
  enable_testing()
  add_executable(naim-prompt-budget-tests
    tests/prompt_token_budget_tests.cpp
    common/src/runtime/prompt_token_budget.cpp
    common/src/runtime/prompt_token_budget_error.cpp
    common/src/runtime/prompt_tokenizer.cpp)
  target_include_directories(naim-prompt-budget-tests PRIVATE common/include)
  target_link_libraries(naim-prompt-budget-tests PRIVATE nlohmann_json::nlohmann_json)
  naim_enable_strict_warnings(naim-prompt-budget-tests)
  add_test(NAME prompt-token-budget-inspection COMMAND naim-prompt-budget-tests)
  set_tests_properties(prompt-token-budget-inspection PROPERTIES TIMEOUT 30)
  add_executable(naim-provided-context-tests
    tests/provided_context_policy_tests.cpp
    controller/src/interaction/provided_context_policy.cpp)
  target_include_directories(naim-provided-context-tests PRIVATE controller/include)
  target_link_libraries(naim-provided-context-tests PRIVATE nlohmann_json::nlohmann_json)
  naim_enable_strict_warnings(naim-provided-context-tests)
  add_test(NAME provided-context-policy COMMAND naim-provided-context-tests)
  set_tests_properties(provided-context-policy PROPERTIES TIMEOUT 30)
  add_executable(naim-mcp-keys-tests
    tests/mcp_keys_tests.cpp
    controller/src/mcp/mcp_keys.cpp
    controller/src/model/model_library_metadata.cpp
    controller/src/training/training_budget.cpp)
  target_include_directories(naim-mcp-keys-tests PRIVATE controller/include)
  target_link_libraries(naim-mcp-keys-tests PRIVATE naim-common Threads::Threads)
  naim_enable_strict_warnings(naim-mcp-keys-tests)
  add_test(NAME private-mcp-keys COMMAND naim-mcp-keys-tests)
  set_tests_properties(private-mcp-keys PROPERTIES TIMEOUT 60)
  add_executable(naim-email-notifications-tests
    tests/email_notifications_tests.cpp
    controller/src/notifications/email_service.cpp
    controller/src/notifications/mail.cpp)
  target_include_directories(naim-email-notifications-tests PRIVATE controller/include)
  target_link_libraries(naim-email-notifications-tests PRIVATE naim-common CURL::libcurl OpenSSL::Crypto)
  naim_enable_strict_warnings(naim-email-notifications-tests)
  add_test(NAME personal-email-notifications COMMAND naim-email-notifications-tests)

  add_executable(naim-skills-factory-storage-tests
    common/src/state/skills_factory_repository_tests.cpp)
  target_link_libraries(naim-skills-factory-storage-tests PRIVATE naim-common Threads::Threads)
  naim_enable_strict_warnings(naim-skills-factory-storage-tests)
  add_test(NAME canonical-skills-storage COMMAND naim-skills-factory-storage-tests)
  set_tests_properties(canonical-skills-storage PROPERTIES TIMEOUT 120)

  if(UNIX AND NAIM_ENABLE_LLAMA_RUNTIME AND TARGET naim-inferctl)
    # Link the real infer implementation, including ProxyHttpRequest. Reuse the
    # production source/dependency lists without adding infer/llama to naim-tests.
    get_target_property(_infer_proxy_sources naim-inferctl SOURCES)
    list(FILTER _infer_proxy_sources EXCLUDE REGEX "/main\\.cpp$")
    get_target_property(_infer_proxy_includes naim-inferctl INCLUDE_DIRECTORIES)
    get_target_property(_infer_proxy_libraries naim-inferctl LINK_LIBRARIES)
    add_executable(naim-infer-http-proxy-tests
      runtime/infer/src/runtime/infer_http_proxy_tests.cpp
      ${_infer_proxy_sources})
    target_include_directories(naim-infer-http-proxy-tests PRIVATE ${_infer_proxy_includes})
    target_link_libraries(naim-infer-http-proxy-tests PRIVATE
      ${_infer_proxy_libraries} Threads::Threads)
    naim_enable_strict_warnings(naim-infer-http-proxy-tests)
    add_test(NAME infer-http-proxy-thinking-authority COMMAND naim-infer-http-proxy-tests)
    set_tests_properties(infer-http-proxy-thinking-authority PROPERTIES TIMEOUT 30)
  endif()

  if(NAIM_ENABLE_LLAMA_RUNTIME AND NAIM_ENABLE_VULKAN)
    add_executable(naim-vulkan-inference-tests
      tests/vulkan_inference_tests.cpp
      runtime/infer/src/runtime/llama_library_engine.cpp)
    target_include_directories(naim-vulkan-inference-tests PRIVATE runtime/infer/include)
    target_link_libraries(naim-vulkan-inference-tests PRIVATE llama nlohmann_json::nlohmann_json)
    naim_enable_strict_warnings(naim-vulkan-inference-tests)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
      add_test(NAME vulkan-image-build-scope
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/vulkan_image_build_tests.py)
      set_tests_properties(vulkan-image-build-scope PROPERTIES TIMEOUT 30)
    endif()
    set(NAIM_VULKAN_TEST_MODEL "" CACHE FILEPATH "Local GGUF used for the optional Vulkan inference test")
    if(NAIM_VULKAN_TEST_MODEL)
      add_test(NAME vulkan-inference COMMAND naim-vulkan-inference-tests "${NAIM_VULKAN_TEST_MODEL}")
      set_tests_properties(vulkan-inference PROPERTIES TIMEOUT 120)
    endif()
  endif()

  # Delegation test/implementation sources.
    add_executable(naim-task-delegation-tests
      tests/task_delegation_tests.cpp
      controller/src/delegation/task_delegation.cpp
      server-connector/src/connector_relay.cpp
      server-connector/src/connector_store.cpp
      controller/src/training/training_controller_transport.cpp)
    target_include_directories(naim-task-delegation-tests PRIVATE
      controller/include server-connector/include)
    target_link_libraries(naim-task-delegation-tests PRIVATE
      naim-common CURL::libcurl Threads::Threads)
    naim_enable_strict_warnings(naim-task-delegation-tests)
    add_test(NAME secure-task-delegation COMMAND naim-task-delegation-tests)
    set_tests_properties(secure-task-delegation PROPERTIES TIMEOUT 30)
    if(UNIX)
      find_package(Python3 QUIET COMPONENTS Interpreter)
      if(Python3_Interpreter_FOUND)
        add_test(NAME task-delegation-http
          COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/task_delegation_http_test.py
            --controller $<TARGET_FILE:naim-controller>
            --connector $<TARGET_FILE:naim-server-connector>)
        set_tests_properties(task-delegation-http PROPERTIES TIMEOUT 120)
        add_test(NAME torch-backend-selection
          COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/torch_backend_installer_test.py)
        set_tests_properties(torch-backend-selection PROPERTIES TIMEOUT 30)
      endif()
    endif()
    set(NAIM_DELEGATION_TEST_SOURCES
      controller/src/delegation/task_delegation.cpp
      controller/src/delegation/task_delegation_http.cpp
      controller/src/delegation/task_delegation_http_tests.cpp
      controller/src/app/controller_connector_service.cpp
      controller/src/communication/communication_http_service.cpp
      server-connector/src/connector_store.cpp
      server-connector/src/connector_store_tests.cpp
    )

  if(UNIX AND NOT APPLE)
    add_executable(naim-model-device-admission-probe
      tests/model_device_admission_probe.cpp
      hostd/src/app/hostd_model_device_admission.cpp)
    target_include_directories(naim-model-device-admission-probe PRIVATE hostd/include)
    target_link_libraries(naim-model-device-admission-probe PRIVATE naim-common)
    naim_enable_strict_warnings(naim-model-device-admission-probe)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
      add_test(NAME model-device-admission COMMAND "${Python3_EXECUTABLE}" -I
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/model_device_admission_tests.py"
        "$<TARGET_FILE:naim-model-device-admission-probe>")
      set_tests_properties(model-device-admission PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77)
    endif()
  endif()

  add_executable(naim-http-transport-probe
    tests/controller_http_transport_probe.cpp
    runtime/interaction/src/interaction_prompt_budget.cpp
    controller/src/voice/plane_voice_service.cpp
    controller/src/skills/plane_skills_target_resolver.cpp
    hostd/src/app/hostd_runtime_http_proxy.cpp
    controller/src/http/controller_http_transport.cpp
    controller/src/http/scoped_interaction_client_cancellation.cpp
    controller/src/infra/controller_network_manager.cpp)
  target_include_directories(naim-http-transport-probe PRIVATE common/include controller/include hostd/include runtime/interaction/include)
  target_link_libraries(naim-http-transport-probe PRIVATE naim-common Threads::Threads)
  if(WIN32)
    target_link_libraries(naim-http-transport-probe PRIVATE ws2_32)
  endif()
  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_Interpreter_FOUND)
    if(UNIX)
      add_test(NAME runtime-security-installer COMMAND "${Python3_EXECUTABLE}" -I
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/install-runtime-security-tests.py")
      add_test(NAME runtime-parent-migration COMMAND "${Python3_EXECUTABLE}" -I
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/migrate-runtime-parents-tests.py")
      set_tests_properties(runtime-security-installer runtime-parent-migration PROPERTIES TIMEOUT 30)
    endif()
    if(TARGET naim-inferctl)
      add_test(NAME model-runtime-boot-control COMMAND "${Python3_EXECUTABLE}" -I
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/model_runtime_boot_control.py" "$<TARGET_FILE:naim-inferctl>")
      set_tests_properties(model-runtime-boot-control PROPERTIES TIMEOUT 20)
    endif()
    if(TARGET naim-interactiond)
      add_test(NAME interaction-required-auth-startup COMMAND "${Python3_EXECUTABLE}" -I
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/interaction_required_auth_startup.py"
        "$<TARGET_FILE:naim-interactiond>")
      set_tests_properties(interaction-required-auth-startup PROPERTIES TIMEOUT 10)
    endif()
    if(UNIX AND NOT APPLE)
      add_test(NAME unicode-runtime-artifacts COMMAND "${Python3_EXECUTABLE}" -I
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/unicode_runtime_artifact_tests.py")
      set_tests_properties(unicode-runtime-artifacts PROPERTIES TIMEOUT 120)
      add_test(NAME voice-model-gateway-auth COMMAND "${Python3_EXECUTABLE}" -I
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime/voice-maker/test_gateway_auth.py")
      set_tests_properties(voice-model-gateway-auth PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77)
      add_test(NAME voice-key-identities COMMAND "${Python3_EXECUTABLE}" -I
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/voice_key_identity_tests.py")
      set_tests_properties(voice-key-identities PROPERTIES TIMEOUT 15 SKIP_RETURN_CODE 77)
    endif()
    add_test(NAME voice-runtime-boundary COMMAND "${Python3_EXECUTABLE}" -I
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/voice_runtime_boundary_tests.py")
    set_tests_properties(voice-runtime-boundary PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77)
    add_test(NAME prompt-token-budget-contract COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/prompt_token_budget_contract.py"
      "$<TARGET_FILE:naim-http-transport-probe>")
    set_tests_properties(prompt-token-budget-contract PROPERTIES TIMEOUT 60)
    add_test(NAME controller-buffered-http-framing COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/controller_http_transport_contract.py"
      "$<TARGET_FILE:naim-http-transport-probe>")
    set_tests_properties(controller-buffered-http-framing PROPERTIES TIMEOUT 60)
    add_test(NAME voice-service-private-routes COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/voice_service_route_contract.py"
      "$<TARGET_FILE:naim-http-transport-probe>")
    set_tests_properties(voice-service-private-routes PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77)
  endif()

  # Add a single executable for all tests
  add_executable(
    naim-tests
    tests/main.cpp
    controller/src/interaction/interaction_dispatch_tests.cpp
    # common
    common/src/knowledge/knowledge_contract_tests.cpp
    common/src/core/bounded_http_socket_tests.cpp
    common/src/runtime/model_adapter_tests.cpp
    common/src/runtime/runtime_status_tests.cpp
    common/src/state/desired_state_v2_validator_tests.cpp
    common/src/state/desired_state_v2_projector_tests.cpp
    common/src/state/assignment_repository_tests.cpp
    common/src/state/event_repository_tests.cpp
    common/src/planning/compose_renderer_tests.cpp
    common/src/planning/execution_plan_tests.cpp
    common/src/state/worker_group_topology_tests.cpp
    runtime/infer/src/runtime/infer_readiness_policy_tests.cpp
    runtime/infer/src/runtime/infer_prewarm_profile.cpp
    runtime/infer/src/runtime/infer_prewarm_profile_tests.cpp
    controller/src/app/controller_language_support_tests.cpp
    runtime/infer/src/runtime/vllm_launch_argument_builder.cpp

    # runtime/knowledge
    runtime/knowledge/src/knowledge_store_tests.cpp
    runtime/knowledge/src/knowledge_store_keys.cpp
    runtime/knowledge/src/knowledge_text_processor.cpp
    runtime/knowledge/src/rocksdb_json_repository.cpp
    runtime/knowledge/src/knowledge_graph_activity.cpp
    runtime/knowledge/src/knowledge_index_links.cpp
    runtime/knowledge/src/knowledge_graph.cpp
    runtime/knowledge/src/knowledge_store.cpp
    runtime/knowledge/src/knowledge_client_sync_access.cpp
    runtime/knowledge/src/client_sync_record_policy.cpp
    runtime/knowledge/src/knowledge_client_sync_access_tests.cpp

    # controller
    controller/src/notifications/email_http.cpp
    controller/src/notifications/email_service.cpp
    controller/src/notifications/mail.cpp
    controller/src/interaction/interaction_public_response.cpp
    controller/src/interaction/interaction_public_response_tests.cpp
    controller/src/plane/plane_mutation_service.cpp
    controller/src/plane/plane_desired_state_request_parser.cpp
    controller/src/plane/plane_desired_state_request_parser_tests.cpp
    controller/src/app/controller_composition_support.cpp
    controller/src/app/controller_composition_support_tests.cpp
    controller/src/app/controller_knowledge_maintenance_service.cpp
    controller/src/app/controller_knowledge_maintenance_service_tests.cpp
    controller/src/app/controller_listener_policy.cpp
    controller/src/app/controller_listener_policy_tests.cpp
    controller/src/app/controller_request_context.cpp
    controller/src/app/controller_time_support.cpp
    controller/src/infra/controller_request_support.cpp
    controller/src/infra/controller_network_manager.cpp
    controller/src/model/model_conversion_service.cpp
    controller/src/model/model_library_node_placement.cpp
    controller/src/model/model_library_service.cpp
    controller/src/model/model_library_metadata.cpp
    controller/src/model/model_library_service_tests.cpp
    controller/src/model/model_library_support.cpp
    controller/src/training/training_progress_store.cpp
    controller/src/training/training_service.cpp
    controller/src/training/training_storage_lifecycle.cpp
    controller/src/training/training_storage_service.cpp
    controller/src/training/training_upload_service.cpp
    controller/src/training/training_uploads.cpp
    controller/src/training/training_credentials.cpp
    controller/src/mcp/mcp_keys.cpp
    controller/src/mcp/mcp_operations.cpp
    controller/src/mcp/mcp_http.cpp
    controller/src/mcp/mcp_access_tests.cpp
    controller/src/training/training_budget.cpp
    controller/src/training/training_controller_link.cpp
    controller/src/training/training_controller_checks.cpp
    controller/src/training/training_controller_http.cpp
    controller/src/training/training_controller_transport.cpp
    controller/src/training/training_artifacts.cpp
    controller/src/training/training_artifact_cleanup.cpp
    controller/src/training/training_recovery.cpp
    controller/src/training/training_native_artifacts.cpp
    controller/src/training/training_artifact_cleanup_tests.cpp
    controller/src/training/training_report_reuse.cpp
    controller/src/training/training_report_reuse_tests.cpp
    controller/src/training/training_artifacts_tests.cpp
    controller/src/training/training_workspace_lifecycle_tests.cpp
    controller/src/training/training_budget_service.cpp
    controller/src/training/training_storage_tests.cpp
    controller/src/training/training_upload_tests.cpp
    controller/src/training/training_budget_tests.cpp
    controller/src/training/training_controller_link_tests.cpp
    controller/src/training/training_controller_checks_tests.cpp
    controller/src/training/training_controller_http_tests.cpp
    controller/src/training/training_budget_service_tests.cpp
    controller/src/training/training_workflow.cpp
  controller/src/training/training_executor_contract.cpp
    controller/src/training/training_service_tests.cpp
    controller/src/training/training_workflow_tests.cpp
    controller/src/observation/plane_observation_matcher.cpp
    controller/src/bundle/bundle_cli_service.cpp
    controller/src/bundle/bundle_cli_service_tests.cpp
    controller/src/infra/controller_action.cpp
    controller/src/http/controller_http_transport.cpp
    controller/src/http/scoped_interaction_client_cancellation.cpp
    controller/src/infra/controller_print_service.cpp
    controller/src/infra/controller_runtime_support_service.cpp
    controller/src/infra/controller_event_service.cpp
    controller/src/scheduler/assignment_orchestration_service.cpp
    controller/src/plane/desired_state_policy_service.cpp
    controller/src/plane/plane_realization_service.cpp
    controller/src/skills/plane_skills_target_resolver.cpp
    controller/src/host/host_assignment_reconciliation_service.cpp
    controller/src/plane/controller_state_service.cpp
    controller/src/plane/plane_deletion_support.cpp
    controller/src/plane/plane_service.cpp
    controller/src/plane/plane_deletion_support_tests.cpp
    controller/src/app/controller_language_support.cpp
    controller/src/browsing/interaction_browsing_service.cpp
    controller/src/browsing/plane_browsing_service.cpp
    controller/src/interaction/interaction_completion_policy_support.cpp
    controller/src/interaction/interaction_contract_responder.cpp
    controller/src/interaction/interaction_model_identity_builder.cpp
    controller/src/interaction/interaction_payload_builder.cpp
    controller/src/interaction/provided_context_policy.cpp
    controller/src/interaction/interaction_request_contract_support.cpp
    controller/src/interaction/interaction_request_identity_support.cpp
    controller/src/interaction/interaction_request_payload_support.cpp
    controller/src/interaction/interaction_replica_group_summary_builder.cpp
    controller/src/interaction/interaction_runtime_text_support.cpp
    controller/src/interaction/interaction_text_post_processor.cpp
    controller/src/interaction/interaction_upstream_event_parser.cpp
    controller/src/interaction/interaction_utf8_payload_sanitizer.cpp
    controller/src/interaction/interaction_service.cpp
    controller/src/plane/plane_dashboard_skills_summary_service.cpp
    controller/src/skills/plane_skill_contextual_resolver_service.cpp
    controller/src/skills/plane_skills_service.cpp
    controller/src/skills/plane_skills_service_tests.cpp
    controller/src/skills/plane_skill_catalog_service.cpp
    controller/src/skills/skills_factory_service.cpp
    controller/src/skills/skills_factory_service_tests.cpp
    controller/src/plane/dashboard_service.cpp
    controller/src/plane/plane_placement_payload_builder.cpp
    controller/src/plane/dashboard_service_tests.cpp
    controller/src/read_model/state_aggregate_loader.cpp
    controller/src/scheduler/scheduler_domain_service.cpp
    controller/src/scheduler/scheduler_view_service.cpp
    controller/src/web/web_ui_service.cpp
    controller/src/web/web_ui_service_tests.cpp
    controller/src/plane/plane_registry_query_support.cpp
    controller/src/plane/plane_registry_service.cpp
    controller/src/plane/plane_registry_service_tests.cpp
    controller/src/auth/webauthn_service.cpp
    controller/src/auth/webauthn_service_tests.cpp
    controller/src/observation/plane_observation_matcher_tests.cpp
    controller/src/telemetry/telemetry_live_store_tests.cpp
    controller/src/read_model/read_model_service.cpp
    controller/src/read_model/read_model_service_tests.cpp
    controller/src/auth/auth_http_service.cpp
    controller/src/auth/auth_http_service_tests.cpp
    controller/src/auth/auth_http_support.cpp
    controller/src/auth/auth_payload_service.cpp
    controller/src/auth/auth_support_service.cpp
    controller/src/host/host_registry_service.cpp
    controller/src/knowledge/knowledge_vault_service_repository.cpp
    controller/src/host/host_registry_service_tests.cpp
    controller/src/host/hostd_http_service.cpp
    controller/src/host/hostd_session_store.cpp
    controller/src/host/hostd_http_service_tests.cpp
    controller/src/host/hostd_http_support.cpp
    controller/src/browsing/interaction_browsing_service_tests.cpp
    controller/src/interaction/interaction_request_payload_support_tests.cpp
    controller/src/interaction/interaction_completion_policy_support_tests.cpp
    controller/src/interaction/interaction_request_contract_support_tests.cpp
    controller/src/interaction/interaction_request_identity_support_tests.cpp
    controller/src/interaction/interaction_model_identity_builder_tests.cpp
    controller/src/interaction/interaction_runtime_text_support_tests.cpp
    controller/src/interaction/interaction_text_post_processor_tests.cpp
    controller/src/interaction/interaction_upstream_event_parser_tests.cpp
    controller/src/interaction/interaction_conversation_payload_builder.cpp
    controller/src/interaction/interaction_conversation_payload_builder_tests.cpp
    ${NAIM_CONTROLLER_TELEMETRY_SOURCES}

    controller/src/interaction/interaction_context_compression_service.cpp
    controller/src/interaction/interaction_conversation_payload_builder.cpp
    controller/src/interaction/interaction_context_compression_service_tests.cpp
    controller/src/interaction/interaction_conversation_record_builder.cpp
    controller/src/interaction/interaction_conversation_record_builder_tests.cpp
    controller/src/app/controller_time_support.cpp
    controller/src/interaction/interaction_conversation_archive_service.cpp
    controller/src/interaction/interaction_conversation_archive_service_tests.cpp
    controller/src/interaction/interaction_stream_http_error_response_builder_tests.cpp
    controller/src/interaction/interaction_sse_frame_builder_tests.cpp
    controller/src/interaction/interaction_stream_http_request_preparation_service_tests.cpp
    controller/src/interaction/interaction_continuation_payload_builder_tests.cpp
    controller/src/interaction/interaction_plane_resolver_tests.cpp
    controller/src/interaction/interaction_http_support_tests.cpp
    controller/src/interaction/interaction_replica_group_summary_builder_tests.cpp
    controller/src/interaction/interaction_utf8_payload_sanitizer_tests.cpp
    controller/src/maglev/maglev_device_http_service_tests.cpp
	controller/src/app/controller_listener_policy_tests.cpp

    controller/src/auth/auth_http_service.cpp
    controller/src/auth/auth_http_support.cpp
    controller/src/auth/auth_payload_service.cpp
    controller/src/auth/auth_support_service.cpp
    controller/src/auth/webauthn_service.cpp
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
    controller/src/app/controller_listener_policy.cpp
    controller/src/app/controller_plane_support.cpp
    controller/src/app/controller_read_model_support.cpp
    controller/src/app/controller_route_summary_builder.cpp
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
    controller/src/maglev/maglev_device_http_service.cpp
    controller/src/infra/controller_network_manager.cpp
    controller/src/http/controller_http_server_support.cpp
    controller/src/http/controller_http_transport.cpp
    controller/src/http/scoped_interaction_client_cancellation.cpp
    controller/src/infra/controller_remote_client.cpp
    controller/src/plane/desired_state_policy_service.cpp
    controller/src/browsing/interaction_browsing_service.cpp
    controller/src/browsing/plane_browsing_service.cpp
    controller/src/voice/plane_voice_service.cpp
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
    controller/src/interaction/interaction_context_compression_service.cpp
    controller/src/interaction/interaction_contract_responder.cpp
    controller/src/interaction/interaction_conversation_service.cpp
    controller/src/interaction/interaction_http_service.cpp
    controller/src/interaction/interaction_http_executor_factory.cpp
    controller/src/interaction/interaction_http_support.cpp
    controller/src/interaction/interaction_model_identity_builder.cpp
    controller/src/interaction/interaction_payload_builder.cpp
    controller/src/interaction/provided_context_policy.cpp
    controller/src/interaction/interaction_request_contract_support.cpp
    controller/src/interaction/interaction_request_identity_support.cpp
    controller/src/interaction/interaction_request_payload_support.cpp
    controller/src/interaction/interaction_replica_group_summary_builder.cpp
    controller/src/interaction/interaction_runtime_text_support.cpp
    controller/src/interaction/interaction_sse_frame_builder.cpp
    controller/src/interaction/interaction_stream_http_error_response_builder.cpp
    controller/src/interaction/interaction_stream_http_error_response_builder_tests.cpp
    controller/src/interaction/interaction_request_contract_support.cpp
    controller/src/interaction/interaction_text_post_processor.cpp
    controller/src/interaction/interaction_upstream_event_parser.cpp
    controller/src/observation/plane_observation_matcher.cpp
    controller/src/interaction/interaction_sse_frame_builder.cpp
    controller/src/interaction/interaction_sse_frame_builder_tests.cpp
    controller/src/auth/auth_support_service.cpp
    controller/src/auth/webauthn_service.cpp
    controller/src/browsing/plane_browsing_service.cpp
    controller/src/http/controller_http_transport.cpp
    controller/src/http/scoped_interaction_client_cancellation.cpp
    controller/src/interaction/interaction_conversation_service.cpp
    controller/src/interaction/interaction_conversation_service_tests.cpp
    controller/src/interaction/interaction_model_identity_builder.cpp
    controller/src/interaction/interaction_replica_group_summary_builder.cpp
    controller/src/interaction/interaction_runtime_text_support.cpp
    controller/src/interaction/interaction_service.cpp
    controller/src/interaction/interaction_stream_http_request_preparation_service.cpp
    controller/src/interaction/interaction_stream_http_request_preparation_service_tests.cpp
    controller/src/skills/plane_skills_service.cpp
    controller/src/interaction/interaction_continuation_payload_builder.cpp
    controller/src/interaction/interaction_continuation_payload_builder_tests.cpp
    controller/src/app/controller_language_support.cpp
    controller/src/interaction/interaction_http_support.cpp
    controller/src/interaction/interaction_http_service.cpp
    controller/src/interaction/interaction_http_executor_factory.cpp
    controller/src/interaction/interaction_payload_builder.cpp
    controller/src/interaction/provided_context_policy.cpp
    controller/src/interaction/interaction_plane_resolver_tests.cpp
    controller/src/interaction/interaction_runtime_request_codec.cpp
    controller/src/interaction/interaction_utf8_payload_sanitizer.cpp
    controller/src/interaction/interaction_http_support_tests.cpp
    controller/src/interaction/interaction_runtime_support_service.cpp
    controller/src/plane/desired_state_policy_service.cpp
    controller/src/interaction/interaction_replica_group_summary_builder_tests.cpp
    controller/src/interaction/interaction_utf8_payload_sanitizer_tests.cpp
    controller/src/http/controller_http_server_support.cpp
    controller/src/http/controller_http_server_support_tests.cpp
    controller/src/knowledge/knowledge_vault_http_service.cpp
    controller/src/knowledge/knowledge_vault_service.cpp
    controller/src/knowledge/knowledge_vault_service_repository.cpp
    controller/src/knowledge/knowledge_vault_service_tests.cpp
    controller/src/model/model_library_http_service.cpp
    controller/src/model/model_library_http_support.cpp
    controller/src/model/model_conversion_service.cpp
    controller/src/model/model_library_node_placement.cpp
    controller/src/model/model_library_service.cpp
    controller/src/model/model_library_support.cpp
	controller/src/training/training_progress_store.cpp
	controller/src/training/training_service.cpp
	controller/src/training/training_service_tests.cpp
    controller/src/plane/plane_http_service.cpp
    controller/src/plane/plane_http_support.cpp
    controller/src/plane/plane_dashboard_skills_summary_service.cpp
    controller/src/plane/plane_lifecycle_support.cpp
    controller/src/plane/plane_mutation_service.cpp
    controller/src/plane/plane_realization_service.cpp
    controller/src/plane/plane_registry_query_support.cpp
    controller/src/plane/plane_registry_service.cpp
    controller/src/plane/plane_state_presentation_support.cpp
    controller/src/protocol/protocol_registry_service.cpp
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
    controller/src/skills/plane_skills_target_resolver.cpp
    controller/src/skills/plane_skills_service.cpp
    controller/src/skills/skills_factory_http_service.cpp
    controller/src/skills/skills_factory_service.cpp
    controller/src/scheduler/scheduler_service.cpp
    controller/src/read_model/state_aggregate_loader.cpp
    ${NAIM_CONTROLLER_TELEMETRY_SOURCES}
    controller/src/web/web_ui_service.cpp
    controller/src/app/controller_app.cpp
    controller/src/app/controller_composition_root.cpp

    # connector testing
    controller/src/app/controller_composition_root.cpp
    controller/src/app/controller_component_factory.cpp
    controller/src/app/controller_component_factory_support.cpp
    controller/src/infra/controller_ui_service.cpp
    controller/src/app/controller_cli.cpp
    controller/src/scheduler/scheduler_service.cpp
    controller/src/app/controller_command_line.cpp
    controller/src/scheduler/assignment_orchestration_service.cpp
    controller/src/read_model/read_model_cli_service.cpp
    controller/src/infra/controller_event_service.cpp
    controller/src/scheduler/scheduler_execution_support.cpp
    controller/src/app/controller_http_component_factory.cpp
    controller/src/app/controller_read_model_component_factory.cpp
    controller/src/app/controller_plane_component_factory.cpp

    # runtime
    runtime/browsing/src/browsing_server_tests.cpp
    runtime/interaction/src/interaction_runtime_server_tests.cpp

    runtime/interaction/src/interaction_runtime_server.cpp
    runtime/interaction/src/interaction_prompt_budget.cpp
    runtime/interaction/src/tool_disclosure_service.cpp
    runtime/interaction/src/interaction_runtime_server_tests.cpp

    # launcher
    launcher/src/config/generated_config_loader_tests.cpp
    launcher/src/config/generated_config_loader.cpp
    launcher/src/config/install_layout.cpp
    launcher/src/config/generated_config_loader_tests.cpp
    launcher/src/platform/process_runner.cpp
    launcher/src/platform/process_runner_tests.cpp
    launcher/src/run/hostd_peer_service.cpp
    launcher/src/run/hostd_peer_service_tests.cpp
    common/src/storage/file_batch_tests.cpp
    launcher/src/run/launcher_runtime_lock.cpp
    launcher/src/run/launcher_runtime_lock_tests.cpp

    # hostd
    hostd/src/app/hostd_local_state_support_tests.cpp
    hostd/src/app/hostd_command_support_tests.cpp
    hostd/src/app/hostd_self_update_support_tests.cpp
    hostd/src/app/hostd_install_layout_support_tests.cpp
    hostd/src/app/hostd_runtime_http_proxy_tests.cpp
    hostd/src/app/hostd_training_runtime_command_support_tests.cpp
    hostd/src/app/hostd_post_deploy_support_tests.cpp
    hostd/src/app/hostd_file_support_tests.cpp
    hostd/src/app/hostd_disk_runtime_support_tests.cpp
    hostd/src/app/hostd_desired_state_path_support_tests.cpp
    hostd/src/app/hostd_desired_state_display_support_tests.cpp
    hostd/src/app/hostd_desired_state_apply_plan_support_tests.cpp
    hostd/src/app/hostd_bootstrap_model_artifact_support_tests.cpp
    hostd/src/app/hostd_bootstrap_active_model_support_tests.cpp
    hostd/src/app/hostd_bootstrap_transfer_support_tests.cpp
    hostd/src/app/hostd_bootstrap_model_support_factory_tests.cpp
    hostd/src/app/hostd_reporting_support_tests.cpp
    hostd/src/app/hostd_desired_state_apply_support_tests.cpp
    hostd/src/backend/http_hostd_backend_tests.cpp
    hostd/src/app/hostd_repo_root_support_tests.cpp
    hostd/src/state_apply/hostd_assignment_lock_tests.cpp
    hostd/src/cli/hostd_cli_request_resolution_support_tests.cpp
	hostd/src/app/hostd_system_telemetry_collector_tests.cpp

    hostd/src/app/hostd_training_runtime_command_support.cpp
    hostd/src/app/hostd_command_support.cpp
    hostd/src/app/hostd_desired_state_path_support.cpp
    hostd/src/app/hostd_local_runtime_state_support.cpp
    hostd/src/app/hostd_model_status_admission.cpp
    hostd/src/app/hostd_local_state_path_support.cpp
    hostd/src/app/hostd_local_state_repository.cpp
    hostd/src/app/hostd_runtime_telemetry_support.cpp
    hostd/src/app/hostd_system_telemetry_collector.cpp
    hostd/src/app/hostd_system_telemetry_collector_tests.cpp
    hostd/src/app/hostd_local_state_support_tests.cpp
    hostd/src/app/hostd_command_support_tests.cpp
    hostd/src/app/hostd_self_update_support.cpp
    hostd/src/app/hostd_self_update_support_tests.cpp
    hostd/src/app/hostd_install_layout_support.cpp
    hostd/src/app/hostd_install_layout_support_tests.cpp
    hostd/src/app/hostd_runtime_http_proxy.cpp
    hostd/src/app/hostd_runtime_http_proxy_tests.cpp
    hostd/src/app/hostd_training_runtime_command_support.cpp
    hostd/src/app/hostd_training_gpu_lease.cpp
    hostd/src/app/hostd_training_gpu_receipts.cpp
    hostd/src/app/hostd_training_file_cache.cpp
    hostd/src/app/hostd_training_artifact_publication.cpp
    hostd/src/app/hostd_training_artifact_publication_tests.cpp
    hostd/src/app/hostd_training_workspace_release.cpp
    hostd/src/app/hostd_training_workspace_release_tests.cpp
    hostd/src/app/hostd_training_artifact_cleanup_tests.cpp
    hostd/src/app/hostd_training_gpu_lease_tests.cpp
    hostd/src/app/hostd_training_runtime_command_support_tests.cpp
    hostd/src/app/hostd_training_storage_tests.cpp
    hostd/src/state_apply/hostd_training_upload.cpp
    hostd/src/app/hostd_post_deploy_support.cpp
    hostd/src/app/hostd_repo_root_support.cpp
    hostd/src/app/hostd_post_deploy_support_tests.cpp
    hostd/src/app/hostd_disk_runtime_support.cpp
    hostd/src/app/hostd_file_support.cpp
    hostd/src/app/hostd_disk_runtime_support_tests.cpp
    hostd/src/app/hostd_file_support_tests.cpp
    hostd/src/app/hostd_desired_state_path_support_tests.cpp
    hostd/src/app/hostd_desired_state_display_support.cpp
    hostd/src/app/hostd_desired_state_display_support_tests.cpp
    hostd/src/app/hostd_compose_runtime_support.cpp
    hostd/src/app/hostd_desired_state_apply_plan_support.cpp
    hostd/src/app/hostd_desired_state_apply_plan_support_tests.cpp
    hostd/src/app/hostd_bootstrap_model_artifact_support.cpp
    hostd/src/app/hostd_bootstrap_model_artifact_support_tests.cpp
    hostd/src/app/hostd_bootstrap_active_model_support.cpp
    hostd/src/app/hostd_bootstrap_active_model_support_tests.cpp
    hostd/src/app/hostd_bootstrap_transfer_support.cpp
    hostd/src/app/hostd_observed_state_snapshot_builder.cpp
    hostd/src/app/hostd_reporting_support.cpp
    hostd/src/app/hostd_controller_transport_support.cpp
    hostd/src/app/hostd_controller_transport_support_tests.cpp
    hostd/src/app/hostd_bootstrap_transfer_support_tests.cpp
    hostd/src/app/hostd_bootstrap_model_support.cpp
    hostd/src/app/hostd_bootstrap_model_support_factory.cpp
    hostd/src/app/hostd_bootstrap_model_support_factory_tests.cpp
    hostd/src/app/hostd_container_name_support.cpp
    hostd/src/app/hostd_desired_state_apply_support.cpp
    hostd/src/app/hostd_model_device_admission.cpp
    hostd/src/app/hostd_model_artifact_request_support.cpp
    hostd/src/app/hostd_desired_state_apply_support_tests.cpp
    hostd/src/app/hostd_reporting_support_tests.cpp
    hostd/src/backend/http_hostd_backend.cpp
    hostd/src/backend/http_hostd_backend_tests.cpp
    hostd/src/app/hostd_repo_root_support_tests.cpp
    hostd/src/state_apply/hostd_assignment_lock.cpp
    hostd/src/state_apply/hostd_assignment_lock_tests.cpp
    hostd/src/state_apply/hostd_assignment_service.cpp
    hostd/src/state_apply/hostd_assignment_service_tests.cpp
    hostd/src/observation/hostd_observation_service.cpp
    hostd/src/backend/local_db_hostd_backend.cpp
    hostd/src/cli/hostd_command_line.cpp
    hostd/src/cli/hostd_cli_request_resolution_support.cpp

    # delegation
    ${NAIM_DELEGATION_TEST_SOURCES}

  )

# Combined unique include directories
target_include_directories(
  naim-tests
  PRIVATE
  "${CMAKE_CURRENT_BINARY_DIR}/generated"
  common/include
  controller/include
  runtime/knowledge/include
  common/include
  controller/include
  runtime/interaction/include
  runtime/browsing/include
  runtime/infer/include
  hostd/include
  launcher/include
  server-connector/include
)

# Combined unique library dependencies
target_link_libraries(
  naim-tests
  PRIVATE
  naim-common
  Boost::json
  CURL::libcurl
  nlohmann_json_schema_validator::validator
  naim-webgateway-runtime
  RocksDB::rocksdb
  Threads::Threads
  nlohmann_json::nlohmann_json
  OpenSSL::Crypto
  ${NAIM_EXTRA_DEPENDS_LIB}
)

# Conditional ZSTD linking
if(TARGET zstd::libzstd_shared)
  target_link_libraries(naim-tests PRIVATE zstd::libzstd_shared)
elseif(TARGET zstd::libzstd_static)
  target_link_libraries(naim-tests PRIVATE zstd::libzstd_static)
endif()

# Windows specific library dependency
if(WIN32)
  target_link_libraries(naim-tests PRIVATE ws2_32)
endif()


# Target-specific compile definitions
target_compile_definitions(
  naim-tests
  PRIVATE
  NAIM_LLAMA_CPP_SOURCE_TREE="${llama_cpp_SOURCE_DIR}"
  NAIM_LLAMA_CPP_RUNTIME_OUTPUT_DIR="${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
  NAIM_HOSTD_PEER_SERVICE_TESTING
  NAIM_HOSTD_RUNTIME_HTTP_PROXY_TESTING
)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_test(NAME file-batch-small-stack
    COMMAND bash -c "ulimit -s 512 && exec \"$1\" file_batch_tests"
      naim-file-batch-stack "$<TARGET_FILE:naim-tests>")
endif()

endif()
