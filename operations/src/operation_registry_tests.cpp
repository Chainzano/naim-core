#include <iostream>
#include <set>
#include <stdexcept>
#include <string>

#include "naim/operations/operation_input_schema.h"
#include "naim/operations/operation_registry.h"

namespace {

using naim::operations::OperationInputSchema;
using naim::operations::OperationRegistry;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void TestEachOperationIsUnique() {
  std::set<std::string> names;
  for (const auto& operation : OperationRegistry::All()) {
    Expect(names.insert(operation.name).second, "duplicate operation " + operation.name);
    Expect(operation.name.find('.') != std::string::npos, "wrong name " + operation.name);
    Expect(!operation.description.empty(), operation.name + " has no description");
    Expect(operation.path.starts_with("/api/v1/"), operation.name + " has a wrong path");
    Expect(OperationRegistry::Find(operation.name) == &operation,
           "cannot find " + operation.name);
    Expect(operation.method != "GET" || !operation.body, operation.name + " has a body with GET");
    Expect(operation.body || (operation.fields.empty() && !operation.revision),
           operation.name + " has body fields but no body");
  }
  Expect(OperationRegistry::Find("planes.unknown") == nullptr, "found an unknown operation");
}

// MCP gives an operation without "apply" to keys that can only read.
void TestWritesAreMarked() {
  const std::set<std::string> read_with_body{
      "knowledge.search",
      "knowledge.context",
      "knowledge.graph.overview",
      "knowledge.graph.neighborhood",
      "knowledge.route",
      "models.deletion.status",
      "storage.browse",
      "training.cleanup.status",
      "training.storage.status",
  };
  for (const auto& operation : OperationRegistry::All()) {
    const bool reads = operation.method == "GET" || read_with_body.contains(operation.name);
    Expect(operation.apply != reads, operation.name + " has a wrong apply flag");
  }
}

void TestInputSchema() {
  const auto recover = OperationInputSchema::Of(*OperationRegistry::Find("training.recover"));
  Expect(recover.at("required") == nlohmann::json::array({"id", "action_id", "body"}),
         "the path arguments and the body must be required");
  Expect(recover.at("properties").at("body").at("required") == nlohmann::json::array({"action"}),
         "only the action is a required field");
  Expect(recover.at("properties").at("body").at("properties").at("action").at("enum").size() == 4,
         "the action must have its values");
  const auto update = OperationInputSchema::Of(*OperationRegistry::Find("models.update"));
  const auto& fields = update.at("properties").at("body").at("properties");
  Expect(fields.at("revision").at("minimum") == 0, "a model can have revision 0");
  Expect(fields.at("metadata").at("additionalProperties") == false,
         "the metadata must refuse unknown fields");
}

}  // namespace

int operation_registry_tests() {
  TestEachOperationIsUnique();
  TestWritesAreMarked();
  TestInputSchema();
  std::cout << "operation_registry_tests passed\n";
  return 0;
}
