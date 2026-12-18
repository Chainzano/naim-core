#include <exception>
#include <iostream>
#include <string>

#include "naim/runtime/knowledge/knowledge_runtime_config_loader.h"
#include "naim/runtime/knowledge/knowledge_server.h"
#include "naim/runtime/knowledge/knowledge_store.h"

int main(int argc, char** argv) {
  try {
    const naim::knowledge_runtime::KnowledgeRuntimeConfigLoader config_loader;
    naim::knowledge_runtime::KnowledgeRuntimeConfig config =
        config_loader.LoadFromEnvironment();

    if (argc >= 2 && std::string(argv[1]) == "inspect") {
      naim::knowledge_runtime::KnowledgeStore store(
          config.store_path, config.protected_plane, config.read_only, config.index_links_path);
      store.Open();
      naim::knowledge::KnowledgeSequence checkpoint = 0;
      if (argc >= 4 && std::string(argv[2]) == "--checkpoint-sequence") {
        checkpoint = std::stoll(argv[3]);
      }
      std::cout << store.Status(config.service_id, checkpoint).dump() << "\n";
      return 0;
    }

    std::cout << "[naim-knowledge] booting service=" << config.service_id
              << " node=" << config.node_name << "\n";
    std::cout << "[naim-knowledge] store_path=" << config.store_path.string() << "\n";
    std::cout << "[naim-knowledge] listen=" << config.listen_host << ":" << config.port << "\n";
    std::cout.flush();

    naim::knowledge_runtime::KnowledgeServer server(std::move(config));
    return server.Run();
  } catch (const std::exception& error) {
    std::cerr << "naim-knowledged: " << error.what() << "\n";
    return 1;
  }
}
