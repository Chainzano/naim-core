int file_batch_tests();
#include <chrono>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>
#include <map>
#include <string>

int interaction_public_response_tests();
int interaction_completion_policy_support_tests();
int auth_http_service_tests();
int access_model_tests();
int login_link_http_service_tests();
int credential_admin_http_service_tests();
int plane_rendering_http_service_tests();
int release_rollout_http_service_tests();
int webauthn_service_tests();
int interaction_browsing_service_tests();
int bundle_cli_service_tests();
int host_registry_service_tests();
int node_role_tests();
int campus_service_tests();
int host_assignment_tests();
int hostd_http_service_tests();
int node_transfer_tests();
int runtime_proxy_queue_tests();
int hostd_peer_service_tests();
int peer_image_policy_tests();
int json_depth_tests();
int hostd_vulkan_memory_summary_tests();
int hostd_image_archive_filter_tests();
int interaction_completion_policy_support_tests();
int interaction_context_compression_service_tests();
int interaction_continuation_payload_builder_tests();
int interaction_conversation_service_tests();
int interaction_conversation_archive_service_tests();
int interaction_conversation_payload_builder_tests();
int interaction_conversation_record_builder_tests() ;
int interaction_http_support_tests();
int interaction_dispatch_tests();
int interaction_model_identity_builder_tests();
int interaction_plane_resolver_tests();
int interaction_replica_group_summary_builder_tests();
int interaction_request_contract_support_tests();
int interaction_request_payload_support_tests();
int interaction_request_identity_support_tests();
int interaction_runtime_text_support_tests();

int interaction_sse_frame_builder_tests();
int interaction_stream_http_error_response_builder_tests();

int interaction_stream_http_request_preparation_service_tests();
int interaction_text_post_processor_tests();
int interaction_upstream_event_parser_tests();
int interaction_utf8_payload_sanitizer_tests();
int knowledge_vault_service_tests();
int model_library_service_tests() ;
int hugging_face_hub_tests();
int model_deletion_tests();
int model_deletion_http_tests();
int plane_observation_matcher_tests();
int dashboard_service_tests();
int plane_deletion_support_tests();
int plane_desired_state_request_parser_tests();
int desired_state_v2_validator_tests();
int plane_registry_service_tests();
int process_runner_tests();
int node_security_files_tests();
int node_lock_tests();
int read_model_service_tests();
int runtime_status_tests();
int plane_skills_service_tests();
int plane_skill_runner_client_tests();
int hostd_skill_runner_cgroup_supervisor_tests();
int plane_tools_service_tests();
int plane_skill_call_http_service_tests();
int skill_authoring_service_tests();
int skills_factory_service_tests();
int telemetry_live_store_tests();
int telemetry_workload_tests();
int node_selection_bench_tests();
int training_service_tests();
int training_ownership_tests();
int training_workflow_tests();
int training_storage_tests();
int training_upload_tests();
int training_budget_tests();
int mcp_access_tests();
int mcp_endpoint_tests();
int mcp_protocol_tests();
int mcp_module_tests();
int operation_registry_tests();
int route_table_tests();
int contracts_file_tests();
int control_node_settings_loader_tests();
int control_node_tests();
int client_connections_tests();
int listen_sockets_tests();
int controller_http_server_tests();
int access_audit_tests();
int route_access_tests();
int route_lists_tests();
int route_actions_tests();
int training_controller_link_tests();
int training_controller_checks_tests();
int training_controller_http_tests();
int training_routes_characterization_tests();
int runtime_proxy_characterization_tests();
int plane_vault_access_tests();
int training_access_tests();
int training_artifact_cleanup_tests();
int training_report_reuse_tests();
int training_artifacts_tests();
int training_workspace_lifecycle_tests();
int training_operator_release_tests();
int training_budget_http_service_tests();
int hostd_training_storage_tests();
int hostd_bootstrap_active_model_support_tests();
int hostd_bootstrap_model_artifact_support_tests();
int hostd_bootstrap_model_support_factory_tests();
int hostd_bootstrap_transfer_support_tests();
int hostd_command_support_tests();
int hostd_controller_transport_support_tests();
int hostd_desired_state_apply_plan_support_tests();
int hostd_desired_state_apply_support_tests();
int hostd_desired_state_display_support_tests();
int hostd_desired_state_path_support_tests();
int hostd_file_support_tests();
int hostd_model_library_delete_tests();
int hostd_install_layout_support_tests();
int hostd_kfd_topology_tests();
int hostd_local_state_support_tests();
int hostd_post_deploy_support_tests();
int hostd_reporting_support_tests();
int hostd_system_telemetry_collector_tests();
int hostd_runtime_http_proxy_tests();
int hostd_training_runtime_command_support_tests();
int hostd_training_gpu_lease_tests();
int hostd_training_artifact_publication_tests();
int hostd_training_workspace_release_tests();
int hostd_training_artifact_cleanup_tests();
int hostd_self_update_support_tests();
int http_hostd_backend_tests();
int hostd_assignment_lock_tests();
int hostd_assignment_service_tests();
int generated_config_loader_tests();
int controller_http_server_support_tests();
int controller_composition_support_tests();
int http_message_support_tests();
int client_tests();
int client_request_builder_tests();
int client_stream_tests();
int client_steps_tests();
int cli_session_http_service_tests();
int event_stream_parser_tests();
int file_upload_tests();
int self_connection_tests();
int controller_listener_policy_tests();
int controller_knowledge_maintenance_service_tests();
int assignment_repository_tests();
int compose_renderer_tests();
int execution_plan_tests();
int node_load_tests();
int node_freshness_tests();
int desired_state_v2_projector_tests();
int desired_state_v2_model_members_tests();
int plane_model_members_tests();
int plane_approval_guard_tests();
int plane_app_service_tests();
int plane_state_changes_tests();
int plane_office_settings_tests();
int plane_restart_tests();
int plane_schema_tests();
int public_links_tests();
int peer_controller_client_tests();
int plane_service_tokens_tests();
int account_services_tests();
int sign_in_services_tests();
int executor_profiles_tests();
int event_repository_tests();
int sqlite_store_schema_tests();
int stored_placement_upgrade_tests();
int desired_state_policy_service_tests();
int hostd_repo_root_support_tests();
int knowledge_contract_tests();
int model_adapter_tests();
int browsing_server_tests();
int interaction_runtime_server_tests();
int office_runtime_tests();
int office_reflection_tests();
int plane_office_service_tests();
int plane_office_stream_request_tests();
int plane_office_stream_server_tests();
int plane_reflection_service_tests();
int hostd_disk_runtime_support_tests();
int hostd_host_state_restore_support_tests();
int worker_group_topology_tests();
int infer_readiness_policy_tests();
int replica_affinity_router_tests();
int infer_prewarm_profile_tests();
int gpu_memory_preflight_tests();
int llama_prefill_batch_tests();
int llama_server_launch_tests();
int plane_link_relay_tests();
int controller_language_support_tests();
int knowledge_store_tests();
int connector_store_tests();
int connector_command_line_tests();
int knowledge_client_sync_access_tests();
int knowledge_client_sync_version_tests();
int bounded_http_socket_tests();
int node_selection_tests();
int network_leader_election_tests();
int controller_gossip_tests();
int network_snapshot_tests();
int peer_node_load_exchange_tests();
int delegation_target_tests();
int policy_overrides_tests();
int gossip_service_tests();
int local_node_selector_tests();
int controller_network_snapshot_store_tests();
int gossip_snapshot_network_integration_tests();
int host_placement_handoff_tests();
int leader_pairing_tests();
int leader_route_tests();
int leader_api_tests();
int plane_executor_catalog_tests();

namespace {

void SetTestTemporaryRoot(const std::filesystem::path& path) {
#if defined(_WIN32)
  if (_putenv_s("TEMP", path.string().c_str()) != 0 ||
      _putenv_s("TMP", path.string().c_str()) != 0) {
    throw std::runtime_error("failed to set the native test temporary root");
  }
#else
  if (::setenv("TMPDIR", path.string().c_str(), 1) != 0) {
    throw std::runtime_error("failed to set the native test temporary root");
  }
#endif
}

class ScopedTestTemporaryRoot final {
 public:
  ScopedTestTemporaryRoot() {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    path_ = std::filesystem::temp_directory_path() /
            ("naim-native-tests-" + std::to_string(stamp));
    std::filesystem::create_directories(path_);
    SetTestTemporaryRoot(path_);
  }

  ~ScopedTestTemporaryRoot() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }

  ScopedTestTemporaryRoot(const ScopedTestTemporaryRoot&) = delete;
  ScopedTestTemporaryRoot& operator=(const ScopedTestTemporaryRoot&) = delete;

 private:
  std::filesystem::path path_;
};

}  // namespace

int task_delegation_http_tests();
int prompt_token_budget_tests();
int provided_context_policy_tests();
int mcp_keys_tests();
int email_notifications_tests();
int task_delegation_tests();

int main(int argc, char** argv) {

  try {
    const ScopedTestTemporaryRoot temporary_root;
    const std::map<std::string, int (*)()> named_tests = {
        {"compose_renderer_tests", compose_renderer_tests},
        {"desired_state_v2_validator_tests", desired_state_v2_validator_tests},
        {"desired_state_v2_projector_tests", desired_state_v2_projector_tests},
        {"desired_state_v2_model_members_tests",
         desired_state_v2_model_members_tests},
        {"plane_model_members_tests", plane_model_members_tests},
        {"plane_approval_guard_tests", plane_approval_guard_tests},
        {"plane_app_service_tests", plane_app_service_tests},
        {"plane_state_changes_tests", plane_state_changes_tests},
        {"plane_office_settings_tests", plane_office_settings_tests},
        {"plane_restart_tests", plane_restart_tests},
        {"plane_schema_tests", plane_schema_tests},
        {"public_links_tests", public_links_tests},
        {"peer_controller_client_tests", peer_controller_client_tests},
        {"plane_service_tokens_tests", plane_service_tokens_tests},
        {"account_services_tests", account_services_tests},
        {"sign_in_services_tests", sign_in_services_tests},
        {"executor_profiles_tests", executor_profiles_tests},
        {"interaction_stream_http_request_preparation_service_tests",
         interaction_stream_http_request_preparation_service_tests},
        {"interaction_conversation_service_tests",
         interaction_conversation_service_tests},
        {"interaction_completion_policy_support_tests",
         interaction_completion_policy_support_tests},
        {"interaction_continuation_payload_builder_tests",
         interaction_continuation_payload_builder_tests},
        {"interaction_runtime_server_tests", interaction_runtime_server_tests},
        {"office_runtime_tests", office_runtime_tests},
        {"office_reflection_tests", office_reflection_tests},
        {"plane_office_service_tests", plane_office_service_tests},
        {"plane_office_stream_request_tests", plane_office_stream_request_tests},
        {"plane_office_stream_server_tests", plane_office_stream_server_tests},
        {"plane_reflection_service_tests", plane_reflection_service_tests},
        {"model_adapter_tests", model_adapter_tests},
        {"execution_plan_tests", execution_plan_tests},
        {"node_load_tests", node_load_tests},
        {"node_freshness_tests", node_freshness_tests},
        {"node_selection_tests", node_selection_tests},
        {"network_leader_election_tests", network_leader_election_tests},
        {"controller_gossip_tests", controller_gossip_tests},
        {"network_snapshot_tests", network_snapshot_tests},
        {"peer_node_load_exchange_tests", peer_node_load_exchange_tests},
        {"delegation_target_tests", delegation_target_tests},
        {"policy_overrides_tests", policy_overrides_tests},
        {"gossip_service_tests", gossip_service_tests},
        {"local_node_selector_tests", local_node_selector_tests},
        {"controller_network_snapshot_store_tests", controller_network_snapshot_store_tests},
        {"gossip_snapshot_network_integration_tests", gossip_snapshot_network_integration_tests},
        {"host_placement_handoff_tests", host_placement_handoff_tests},
        {"leader_pairing_tests", leader_pairing_tests},
        {"leader_route_tests", leader_route_tests},
        {"leader_api_tests", leader_api_tests},
        {"plane_executor_catalog_tests", plane_executor_catalog_tests},
        {"interaction_public_response_tests",
         interaction_public_response_tests},
        {"interaction_text_post_processor_tests",
         interaction_text_post_processor_tests},
        {"interaction_http_support_tests", interaction_http_support_tests},
        {"interaction_dispatch_tests", interaction_dispatch_tests},
        {"interaction_context_compression_service_tests",
         interaction_context_compression_service_tests},
        {"interaction_request_contract_support_tests",
         interaction_request_contract_support_tests},
        {"infer_prewarm_profile_tests", infer_prewarm_profile_tests},
        {"gpu_memory_preflight_tests", gpu_memory_preflight_tests},
        {"llama_prefill_batch_tests", llama_prefill_batch_tests},
        {"llama_server_launch_tests", llama_server_launch_tests},
        {"plane_link_relay_tests", plane_link_relay_tests},
        {"controller_language_support_tests",
         controller_language_support_tests},
        {"infer_readiness_policy_tests", infer_readiness_policy_tests},
        {"replica_affinity_router_tests", replica_affinity_router_tests},
        {"auth_http_service_tests", auth_http_service_tests},
        {"access_model_tests", access_model_tests},
        {"login_link_http_service_tests", login_link_http_service_tests},
        {"credential_admin_http_service_tests", credential_admin_http_service_tests},
        {"plane_rendering_http_service_tests", plane_rendering_http_service_tests},
        {"release_rollout_http_service_tests", release_rollout_http_service_tests},
        {"bounded_http_socket_tests", bounded_http_socket_tests},
        {"task_delegation_http_tests", task_delegation_http_tests},
        {"webauthn_service_tests", webauthn_service_tests},
        {"controller_listener_policy_tests", controller_listener_policy_tests},
        {"knowledge_vault_service_tests", knowledge_vault_service_tests},
        {"skills_factory_service_tests", skills_factory_service_tests},
        {"plane_tools_service_tests", plane_tools_service_tests},
        {"plane_skill_call_http_service_tests",
         plane_skill_call_http_service_tests},
        {"skill_authoring_service_tests", skill_authoring_service_tests},
        {"knowledge_store_tests", knowledge_store_tests},
        {"model_library_service_tests", model_library_service_tests},
        {"hugging_face_hub_tests", hugging_face_hub_tests},
        {"model_deletion_tests", model_deletion_tests},
        {"model_deletion_http_tests", model_deletion_http_tests},
        {"knowledge_client_sync_access_tests",
         knowledge_client_sync_access_tests},
        {"knowledge_client_sync_version_tests",
         knowledge_client_sync_version_tests},
        {"training_service_tests", training_service_tests},
        {"training_ownership_tests", training_ownership_tests},
        {"training_workflow_tests", training_workflow_tests},
        {"training_storage_tests", training_storage_tests},
        {"training_upload_tests", training_upload_tests},
        {"training_budget_tests", training_budget_tests},
        {"mcp_access_tests", mcp_access_tests},
        {"mcp_endpoint_tests", mcp_endpoint_tests},
        {"mcp_protocol_tests", mcp_protocol_tests},
        {"mcp_module_tests", mcp_module_tests},
        {"operation_registry_tests", operation_registry_tests},
        {"route_table_tests", route_table_tests},
        {"contracts_file_tests", contracts_file_tests},
        {"control_node_settings_loader_tests", control_node_settings_loader_tests},
        {"control_node_tests", control_node_tests},
        {"client_connections_tests", client_connections_tests},
        {"listen_sockets_tests", listen_sockets_tests},
        {"controller_http_server_tests", controller_http_server_tests},
        {"access_audit_tests", access_audit_tests},
        {"route_access_tests", route_access_tests},
        {"route_lists_tests", route_lists_tests},
        {"route_actions_tests", route_actions_tests},
        {"training_controller_link_tests", training_controller_link_tests},
        {"training_controller_checks_tests", training_controller_checks_tests},
        {"training_controller_http_tests", training_controller_http_tests},
        {"training_routes_characterization_tests",
         training_routes_characterization_tests},
        {"runtime_proxy_characterization_tests", runtime_proxy_characterization_tests},
        {"plane_vault_access_tests", plane_vault_access_tests},
        {"training_access_tests", training_access_tests},
        {"training_artifact_cleanup_tests", training_artifact_cleanup_tests},
        {"training_report_reuse_tests", training_report_reuse_tests},
        {"training_artifacts_tests", training_artifacts_tests},
        {"training_workspace_lifecycle_tests",
         training_workspace_lifecycle_tests},
        {"training_operator_release_tests", training_operator_release_tests},
        {"training_budget_http_service_tests", training_budget_http_service_tests},
        {"hostd_training_storage_tests", hostd_training_storage_tests},
        {"assignment_repository_tests", assignment_repository_tests},
        {"browsing_server_tests", browsing_server_tests},
        {"hostd_controller_transport_support_tests",
         hostd_controller_transport_support_tests},
        {"host_registry_service_tests", host_registry_service_tests},
        {"node_role_tests", node_role_tests},
        {"campus_service_tests", campus_service_tests},
        {"host_assignment_tests", host_assignment_tests},
        {"hostd_http_service_tests", hostd_http_service_tests},
        {"node_transfer_tests", node_transfer_tests},
        {"runtime_proxy_queue_tests", runtime_proxy_queue_tests},
        {"file_batch_tests", file_batch_tests},
        {"hostd_desired_state_apply_plan_support_tests",
         hostd_desired_state_apply_plan_support_tests},
        {"hostd_desired_state_apply_support_tests",
         hostd_desired_state_apply_support_tests},
        {"plane_registry_service_tests", plane_registry_service_tests},
        {"hostd_disk_runtime_support_tests", hostd_disk_runtime_support_tests},
        {"hostd_host_state_restore_support_tests", hostd_host_state_restore_support_tests},
        {"hostd_peer_service_tests", hostd_peer_service_tests},
        {"peer_image_policy_tests", peer_image_policy_tests},
        {"json_depth_tests", json_depth_tests},
        {"hostd_vulkan_memory_summary_tests", hostd_vulkan_memory_summary_tests},
        {"hostd_image_archive_filter_tests", hostd_image_archive_filter_tests},
        {"hostd_training_gpu_lease_tests", hostd_training_gpu_lease_tests},
        {"hostd_training_artifact_publication_tests",
         hostd_training_artifact_publication_tests},
        {"hostd_training_workspace_release_tests",
         hostd_training_workspace_release_tests},
        {"hostd_training_artifact_cleanup_tests",
         hostd_training_artifact_cleanup_tests},
        {"hostd_assignment_service_tests", hostd_assignment_service_tests},
        {"hostd_training_runtime_command_support_tests",
         hostd_training_runtime_command_support_tests},
        {"hostd_bootstrap_model_support_factory_tests",
         hostd_bootstrap_model_support_factory_tests},
        {"hostd_bootstrap_transfer_support_tests",
         hostd_bootstrap_transfer_support_tests},
        {"http_hostd_backend_tests", http_hostd_backend_tests},
        {"node_lock_tests", node_lock_tests},
        {"process_runner_tests", process_runner_tests},
        {"node_security_files_tests", node_security_files_tests},
        {"bundle_cli_service_tests", bundle_cli_service_tests},
        {"connector_store_tests", connector_store_tests},
        {"connector_command_line_tests", connector_command_line_tests},
        {"controller_composition_support_tests",
         controller_composition_support_tests},
        {"http_message_support_tests", http_message_support_tests},
        {"client_tests", client_tests},
        {"client_request_builder_tests", client_request_builder_tests},
        {"client_stream_tests", client_stream_tests},
        {"client_steps_tests", client_steps_tests},
        {"cli_session_http_service_tests", cli_session_http_service_tests},
        {"event_stream_parser_tests", event_stream_parser_tests},
        {"file_upload_tests", file_upload_tests},
        {"self_connection_tests", self_connection_tests},
        {"controller_http_server_support_tests",
         controller_http_server_support_tests},
        {"controller_knowledge_maintenance_service_tests",
         controller_knowledge_maintenance_service_tests},
        {"dashboard_service_tests", dashboard_service_tests},
        {"event_repository_tests", event_repository_tests},
        {"sqlite_store_schema_tests", sqlite_store_schema_tests},
        {"stored_placement_upgrade_tests", stored_placement_upgrade_tests},
        {"desired_state_policy_service_tests", desired_state_policy_service_tests},
        {"generated_config_loader_tests", generated_config_loader_tests},
        {"hostd_assignment_lock_tests", hostd_assignment_lock_tests},
        {"hostd_bootstrap_active_model_support_tests",
         hostd_bootstrap_active_model_support_tests},
        {"hostd_bootstrap_model_artifact_support_tests",
         hostd_bootstrap_model_artifact_support_tests},
        {"hostd_command_support_tests", hostd_command_support_tests},
        {"hostd_desired_state_display_support_tests",
         hostd_desired_state_display_support_tests},
        {"hostd_desired_state_path_support_tests",
         hostd_desired_state_path_support_tests},
        {"hostd_file_support_tests", hostd_file_support_tests},
        {"hostd_model_library_delete_tests", hostd_model_library_delete_tests},
        {"hostd_install_layout_support_tests",
         hostd_install_layout_support_tests},
        {"hostd_kfd_topology_tests", hostd_kfd_topology_tests},
        {"hostd_local_state_support_tests", hostd_local_state_support_tests},
        {"hostd_post_deploy_support_tests", hostd_post_deploy_support_tests},
        {"hostd_repo_root_support_tests", hostd_repo_root_support_tests},
        {"hostd_reporting_support_tests", hostd_reporting_support_tests},
        {"hostd_runtime_http_proxy_tests", hostd_runtime_http_proxy_tests},
        {"hostd_self_update_support_tests", hostd_self_update_support_tests},
        {"hostd_system_telemetry_collector_tests",
         hostd_system_telemetry_collector_tests},
        {"interaction_browsing_service_tests",
         interaction_browsing_service_tests},
        {"interaction_conversation_archive_service_tests",
         interaction_conversation_archive_service_tests},
        {"interaction_conversation_payload_builder_tests",
         interaction_conversation_payload_builder_tests},
        {"interaction_conversation_record_builder_tests",
         interaction_conversation_record_builder_tests},
        {"interaction_model_identity_builder_tests",
         interaction_model_identity_builder_tests},
        {"interaction_plane_resolver_tests", interaction_plane_resolver_tests},
        {"interaction_replica_group_summary_builder_tests",
         interaction_replica_group_summary_builder_tests},
        {"interaction_request_identity_support_tests",
         interaction_request_identity_support_tests},
        {"interaction_request_payload_support_tests",
         interaction_request_payload_support_tests},
        {"interaction_runtime_text_support_tests",
         interaction_runtime_text_support_tests},
        {"interaction_sse_frame_builder_tests",
         interaction_sse_frame_builder_tests},
        {"interaction_stream_http_error_response_builder_tests",
         interaction_stream_http_error_response_builder_tests},
        {"interaction_upstream_event_parser_tests",
         interaction_upstream_event_parser_tests},
        {"interaction_utf8_payload_sanitizer_tests",
         interaction_utf8_payload_sanitizer_tests},
        {"knowledge_contract_tests", knowledge_contract_tests},
        {"plane_deletion_support_tests", plane_deletion_support_tests},
        {"plane_desired_state_request_parser_tests",
         plane_desired_state_request_parser_tests},
        {"plane_observation_matcher_tests", plane_observation_matcher_tests},
        {"plane_skills_service_tests", plane_skills_service_tests},
        {"plane_skill_runner_client_tests", plane_skill_runner_client_tests},
        {"hostd_skill_runner_cgroup_supervisor_tests",
         hostd_skill_runner_cgroup_supervisor_tests},
        {"read_model_service_tests", read_model_service_tests},
        {"runtime_status_tests", runtime_status_tests},
        {"telemetry_live_store_tests", telemetry_live_store_tests},
        {"telemetry_workload_tests", telemetry_workload_tests},
        {"node_selection_bench_tests", node_selection_bench_tests},
        {"worker_group_topology_tests", worker_group_topology_tests},
        {"prompt_token_budget_tests", prompt_token_budget_tests},
        {"provided_context_policy_tests", provided_context_policy_tests},
        {"mcp_keys_tests", mcp_keys_tests},
        {"email_notifications_tests", email_notifications_tests},
        {"task_delegation_tests", task_delegation_tests},
    };
    if (argc > 1) {
      const auto test = named_tests.find(argv[1]);
      if (test == named_tests.end()) {
        std::cerr << "UNKNOWN TEST: " << argv[1] << std::endl;
        return 2;
      }
      try {
        return test->second();
      } catch (const std::exception &error) {
        std::cerr << "SUITE FAILED: " << test->first << ": " << error.what()
                  << std::endl;
        return 1;
      }
    }

    connector_store_tests();
    connector_command_line_tests();
    task_delegation_http_tests();
    knowledge_store_tests();
    knowledge_client_sync_access_tests();
    knowledge_client_sync_version_tests();
    bounded_http_socket_tests();
    knowledge_contract_tests();
    compose_renderer_tests();
    execution_plan_tests();
    node_load_tests();
    node_freshness_tests();
    node_selection_tests();
    network_leader_election_tests();
    controller_gossip_tests();
    network_snapshot_tests();
    peer_node_load_exchange_tests();
    delegation_target_tests();
    policy_overrides_tests();
    gossip_service_tests();
    local_node_selector_tests();
    controller_network_snapshot_store_tests();
    gossip_snapshot_network_integration_tests();
    host_placement_handoff_tests();
    leader_pairing_tests();
    leader_route_tests();
    leader_api_tests();
    plane_executor_catalog_tests();
    model_adapter_tests();
    desired_state_v2_projector_tests();
    desired_state_v2_model_members_tests();
    plane_model_members_tests();
    plane_approval_guard_tests();
    plane_app_service_tests();
    plane_state_changes_tests();
    plane_office_settings_tests();
    hugging_face_hub_tests();
    model_deletion_tests();
    model_deletion_http_tests();
    plane_restart_tests();
    plane_schema_tests();
    public_links_tests();
    peer_controller_client_tests();
    plane_service_tokens_tests();
    account_services_tests();
    sign_in_services_tests();
    executor_profiles_tests();
    assignment_repository_tests();
    event_repository_tests();
    stored_placement_upgrade_tests();
    desired_state_policy_service_tests();

    interaction_completion_policy_support_tests();
    controller_http_server_support_tests();
    controller_composition_support_tests();
    http_message_support_tests();
    client_tests();
    client_request_builder_tests();
    client_stream_tests();
    client_steps_tests();
    cli_session_http_service_tests();
    event_stream_parser_tests();
    file_upload_tests();
    self_connection_tests();
    controller_listener_policy_tests();
    controller_knowledge_maintenance_service_tests();
    auth_http_service_tests();
    access_model_tests();
    login_link_http_service_tests();
    credential_admin_http_service_tests();
    plane_rendering_http_service_tests();
    release_rollout_http_service_tests();
    webauthn_service_tests();
    interaction_browsing_service_tests();
    bundle_cli_service_tests();
    host_registry_service_tests();
    node_role_tests();
    campus_service_tests();
    host_assignment_tests();
    hostd_http_service_tests();
    node_transfer_tests();
    runtime_proxy_queue_tests();
    file_batch_tests();
    hostd_peer_service_tests();
    peer_image_policy_tests();
    json_depth_tests();
    hostd_vulkan_memory_summary_tests();
    hostd_image_archive_filter_tests();
    interaction_completion_policy_support_tests();
    interaction_context_compression_service_tests();
    interaction_continuation_payload_builder_tests();
    interaction_conversation_archive_service_tests();
    interaction_conversation_service_tests();
    interaction_conversation_payload_builder_tests();
    interaction_conversation_record_builder_tests() ;
    interaction_http_support_tests();
    interaction_dispatch_tests();
    interaction_model_identity_builder_tests();
    interaction_plane_resolver_tests();
    interaction_public_response_tests();
    interaction_replica_group_summary_builder_tests();
    interaction_request_contract_support_tests();
    interaction_request_payload_support_tests();
    interaction_request_identity_support_tests();
    interaction_runtime_text_support_tests();

    interaction_sse_frame_builder_tests();
    interaction_stream_http_error_response_builder_tests();

    interaction_stream_http_request_preparation_service_tests();
    interaction_text_post_processor_tests();
    interaction_upstream_event_parser_tests();
    interaction_utf8_payload_sanitizer_tests();
    knowledge_vault_service_tests();
    model_library_service_tests() ;
    plane_observation_matcher_tests();
    dashboard_service_tests();
    plane_deletion_support_tests();
    plane_desired_state_request_parser_tests();
    desired_state_v2_validator_tests();
    plane_registry_service_tests();
    process_runner_tests();
    node_security_files_tests();
    node_lock_tests();
    read_model_service_tests();
    runtime_status_tests();
    plane_skills_service_tests();
    plane_skill_runner_client_tests();
    hostd_skill_runner_cgroup_supervisor_tests();
    skills_factory_service_tests();
    plane_tools_service_tests();
    plane_skill_call_http_service_tests();
    skill_authoring_service_tests();
    telemetry_live_store_tests();
    telemetry_workload_tests();
    node_selection_bench_tests();
    training_service_tests();
    training_ownership_tests();
    training_workflow_tests();
    training_storage_tests();
    training_upload_tests();
    training_budget_tests();
    mcp_access_tests();
    mcp_endpoint_tests();
    mcp_protocol_tests();
    mcp_module_tests();
    operation_registry_tests();
    route_table_tests();
    contracts_file_tests();
    control_node_settings_loader_tests();
    control_node_tests();
    client_connections_tests();
    listen_sockets_tests();
    controller_http_server_tests();
    access_audit_tests();
    route_access_tests();
    route_lists_tests();
    route_actions_tests();
    training_controller_link_tests();
    training_controller_checks_tests();
    training_controller_http_tests();
    training_routes_characterization_tests();
    runtime_proxy_characterization_tests();
    plane_vault_access_tests();
    training_access_tests();
    training_artifact_cleanup_tests();
    training_report_reuse_tests();
    training_artifacts_tests();
    training_workspace_lifecycle_tests();
    training_operator_release_tests();
    training_budget_http_service_tests();
    hostd_training_storage_tests();
    hostd_bootstrap_active_model_support_tests();
    hostd_bootstrap_model_artifact_support_tests();
    hostd_bootstrap_model_support_factory_tests();
    hostd_bootstrap_transfer_support_tests();
    hostd_command_support_tests();
    hostd_controller_transport_support_tests();
    hostd_desired_state_apply_plan_support_tests();
    hostd_desired_state_apply_support_tests();
    hostd_desired_state_display_support_tests();
    hostd_desired_state_path_support_tests();
    hostd_file_support_tests();
    hostd_model_library_delete_tests();
    hostd_install_layout_support_tests();
    hostd_kfd_topology_tests();
    hostd_local_state_support_tests();
    hostd_post_deploy_support_tests();
    hostd_reporting_support_tests();
    hostd_system_telemetry_collector_tests();
    hostd_runtime_http_proxy_tests();
    hostd_training_runtime_command_support_tests();
    hostd_training_gpu_lease_tests();
    hostd_training_artifact_publication_tests();
    hostd_training_workspace_release_tests();
    hostd_training_artifact_cleanup_tests();
    hostd_self_update_support_tests();
    http_hostd_backend_tests();
    hostd_assignment_lock_tests();
    hostd_assignment_service_tests();
    hostd_repo_root_support_tests();
    generated_config_loader_tests();
    browsing_server_tests();
    interaction_runtime_server_tests();
    office_runtime_tests();
    office_reflection_tests();
    plane_office_service_tests();
    plane_office_stream_request_tests();
    plane_office_stream_server_tests();
    plane_reflection_service_tests();
    hostd_disk_runtime_support_tests();
    hostd_host_state_restore_support_tests();
    worker_group_topology_tests();
    prompt_token_budget_tests();
    provided_context_policy_tests();
    mcp_keys_tests();
    email_notifications_tests();
    task_delegation_tests();
    infer_readiness_policy_tests();
    replica_affinity_router_tests();
    infer_prewarm_profile_tests();
    gpu_memory_preflight_tests();
    llama_prefill_batch_tests();
    llama_server_launch_tests();
    plane_link_relay_tests();
    controller_language_support_tests();

  } catch (const std::exception& e) {
    std::cerr << "THE TESTs IS FAILED" << std::endl;
    std::cerr << "REASON: " << e.what() << std::endl;

    return 1;
  }

  std::cout << "ALL TESTS IS PASSED" << std::endl ;

  return 0;
}
