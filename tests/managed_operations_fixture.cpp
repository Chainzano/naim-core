#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

#include "naim/state/interaction_direct_proxy_secret.h"
#include "naim/state/sqlite_store.h"
#include "naim/state/state_json.h"

// An empty, private database only. This fixture cannot alter an installed
// plane.
int main(int argc, char** argv) {
  try {
    if (argc != 3)
      throw std::runtime_error("fixture requires a new directory and port");
    const std::filesystem::path root = std::filesystem::absolute(argv[1]);
    if (std::filesystem::exists(root))
      throw std::runtime_error("fixture directory exists");
    const int port = std::stoi(argv[2]);
    if (port < 1024 || port > 65535) throw std::runtime_error("invalid port");
    std::filesystem::create_directories(root);
    std::filesystem::permissions(root, std::filesystem::perms::owner_all);
    naim::DesiredState state;
    state.plane_name = "corporate-shared-qa";
    state.plane_shared_disk_name = "corporate-qa";
    state.control_root = root.string();
    state.plane_mode = naim::PlaneMode::Llm;
    state.protected_plane = true;
    state.inference.primary_infer_node = "corporate-qa";
    state.inference.runtime_engine = "vllm";
    state.inference.distributed_backend = "mp";
    state.inference.enable_prefix_caching = false;
    state.inference.max_num_seqs = 1;
    state.gateway.listen_host = "127.0.0.1";
    state.gateway.listen_port = port;
    naim::BootstrapModelSpec model;
    model.model_id = "corporate-qa";
    model.served_model_name = "corporate-qa";
    state.bootstrap_model = model;
    state.interaction = naim::InteractionSettings{};
    state.interaction->max_prompt_tokens = 7168;
    for (const auto& role : {"analysis", "action"}) {
      auto& profile = state.interaction->profiles[role];
      profile.max_prompt_tokens = 7168;
      profile.thinking_enabled = false;
      profile.completion_policy = naim::InteractionSettings::CompletionPolicy{};
      profile.completion_policy->max_continuations = 0;
      profile.completion_policy->max_total_completion_tokens = 512;
    }
    naim::NodeInventory node;
    node.name = "corporate-qa";
    state.nodes.push_back(node);
    naim::InstanceSpec infer;
    infer.name = "infer-corporate-qa";
    infer.role = naim::InstanceRole::Infer;
    infer.plane_name = state.plane_name;
    infer.node_name = node.name;
    state.instances.push_back(infer);
    naim::InstanceSpec interaction;
    interaction.name = "interaction-corporate-qa";
    interaction.role = naim::InstanceRole::Interaction;
    interaction.plane_name = state.plane_name;
    interaction.node_name = node.name;
    interaction.published_ports.push_back({"127.0.0.1", port, port});
    state.instances.push_back(interaction);
    naim::ControllerStore store((root / "controller.sqlite").string());
    store.Initialize();
    store.ReplaceDesiredState(state, 1);
    store.UpdatePlaneState(state.plane_name, "running");
    const auto persisted = store.LoadDesiredState(state.plane_name);
    if (!persisted.has_value())
      throw std::runtime_error("private fixture state cannot be loaded");
    state = *persisted;
    for (const auto& instance : state.instances) {
      if (instance.role == naim::InstanceRole::Interaction) {
        std::ofstream(root / "interaction.port")
            << instance.published_ports.at(0).host_port;
      }
    }
    const auto token =
        store.LoadOrCreateInteractionDirectProxyToken(state.plane_name);
    naim::SetInteractionDirectProxyToken(&state, token);
    std::ofstream(root / "desired-state.v2.json")
        << naim::SerializeDesiredStateJson(state);
    std::ofstream(root / "interaction.token") << token;
    std::cout << "Private QA fixture created\n";
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
