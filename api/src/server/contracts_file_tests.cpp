#include <cstdlib>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/api/knowledge/knowledge_vault_parts.h"
#include "naim/control/plane/plane_schema.h"
#include "naim/control/plane/plane_template.h"
#include "naim/control/training/training_workflow_catalog.h"
#include "naim/control/training/training_workflow_templates.h"

// contracts/naim-contracts.json has the contracts for the clients that do not
// have the source of the library, for example the Web UI. Increase the version
// when a client must change to read the file.

namespace {

using nlohmann::json;

constexpr int kContractVersion = 1;

json ReadJson(const std::string& path) {
  std::ifstream file(NAIM_SOURCE_DIR "/" + path, std::ios::binary);
  if (!file) {
    throw std::runtime_error("cannot read " + path);
  }
  return json::parse(file);
}

json PlaneContract() {
  json templates = json::object();
  for (const auto* mode : {"llm", "compute"}) {
    templates[mode] = naim::controller::PlaneTemplate::Build(mode, {}, json::array());
  }
  return {{"schema", naim::controller::PlaneSchema::Document()},
          {"templates", std::move(templates)},
          {"planes", ReadJson("control/src/plane/plane_schema_planes.json")}};
}

// The answer of GET /api/v1/training/blocks without executors.
json TrainingCatalogue() {
  auto catalogue = naim::controller::TrainingWorkflowCatalog();
  catalogue["templates"] =
      naim::controller::TrainingWorkflowTemplates::Of(catalogue.at("blocks"));
  return catalogue;
}

std::string Exported() {
  using naim::controller::KnowledgeVaultParts;
  const json contracts{
      {"contract_version", kContractVersion},
      // route_table_tests keeps this file equal to the route table.
      {"routes", ReadJson("operations/routes.json")},
      {"knowledge_vault",
       {{"controller_parts", KnowledgeVaultParts::Controller()},
        {"plane_parts", KnowledgeVaultParts::Plane()}}},
      {"plane", PlaneContract()},
      {"training", {{"catalogue", TrainingCatalogue()}}},
  };
  return contracts.dump(1) + "\n";
}

}  // namespace

int contracts_file_tests() {
  const std::string path = NAIM_SOURCE_DIR "/contracts/naim-contracts.json";
  const auto expected = Exported();
  if (std::getenv("NAIM_UPDATE_CONTRACTS_FILE") != nullptr) {
    std::ofstream(path, std::ios::binary) << expected;
  }
  std::ifstream file(path, std::ios::binary);
  const std::string text{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
  if (text != expected) {
    throw std::runtime_error(
        "contracts/naim-contracts.json is not current. Run naim-tests contracts_file_tests with "
        "NAIM_UPDATE_CONTRACTS_FILE=1 and commit the file.");
  }
  return 0;
}
