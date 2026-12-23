#include <algorithm>
#include <iostream>
#include <set>
#include <stdexcept>
#include <string>

#include "naim/operations/mcp_exclusion.h"
#include "naim/operations/operation_input_schema.h"
#include "naim/operations/operation_registry.h"

namespace {

using naim::operations::McpExclusion;
using naim::operations::OperationField;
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
    Expect(operation.body || operation.body_required,
           operation.name + " has an optional body but no body");
    Expect(operation.body_required ||
               (!operation.revision &&
                std::ranges::none_of(operation.fields, &OperationField::required)),
           operation.name + " has a required field in an optional body");
    Expect(!operation.path.contains("{path*}") || operation.query.empty(),
           operation.name + " has query fields, but another service defines them");
    // The body of one operation is a list, and one handler ignores the body.
    static const std::set<std::string> without_fields{"delegation.executors.set",
                                                      "training.storage.plan"};
    Expect(!operation.body || operation.method == "*" || operation.revision ||
               operation.fields.empty() == without_fields.contains(operation.name),
           operation.name + " must name the fields of its body");
    Expect(operation.stream || operation.last_event.empty(),
           operation.name + " has a last event, but its answer is not a stream");
    Expect(operation.method != "*" || (operation.body && !operation.body_required),
           operation.name + " forwards requests with and without a body");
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
      "training.preflight",
      "training.runs.compare",
      "bundles.validate",
      "bundles.preview",
      "bundles.plan",
      "bundles.host-plan",
      "chat.prepare",
      "chat.memory.search",
  };
  for (const auto& operation : OperationRegistry::All()) {
    const bool reads = operation.method == "GET" || read_with_body.contains(operation.name);
    Expect(operation.apply != reads, operation.name + " has a wrong apply flag");
  }
}

void TestMcpOperations() {
  const std::set<std::string> reasons{
      McpExclusion::kApplication, McpExclusion::kConfirmation, McpExclusion::kContact,
      McpExclusion::kCredentials, McpExclusion::kFileAccess,   McpExclusion::kForwarded,
      McpExclusion::kHiddenValues, McpExclusion::kNoGpuBudget, McpExclusion::kStream,
      McpExclusion::kTransfer,     McpExclusion::kTrust};
  for (const auto& operation : OperationRegistry::All()) {
    Expect(operation.mcp_exclusion.empty() || reasons.contains(operation.mcp_exclusion),
           operation.name + " needs an entry for MCP clients or one of the known reasons");
    Expect(!operation.stream || !operation.mcp_exclusion.empty(),
           operation.name + " is a stream, so MCP cannot offer it");
    Expect(!operation.path.contains("{path*}") || !operation.mcp_exclusion.empty(),
           operation.name + " is a forwarded prefix, so MCP cannot offer it");
  }
  // A new operation for MCP clients needs a review of its input schema and of
  // the module that permits it. Then change this number.
  Expect(std::ranges::count_if(OperationRegistry::All(), [](const auto& operation) {
           return operation.mcp_exclusion.empty();
         }) == 165,
         "the number of MCP operations is not the reviewed number");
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
  const auto quantize = OperationInputSchema::Of(*OperationRegistry::Find("models.quantize"));
  Expect(quantize.at("properties").at("body").at("required") ==
             nlohmann::json::array({"source_path"}),
         "the server has a default quantization");
  const auto route = OperationInputSchema::Of(*OperationRegistry::Find("knowledge.route"));
  const auto& route_body = route.at("properties").at("body");
  const auto route_required = route_body.value("required", nlohmann::json::array());
  Expect(std::ranges::find(route_required, "query") == route_required.end() &&
             route_body.at("properties").contains("term"),
         "a knowledge route needs no search terms, and it can have the field term");
  const auto& unregister = *OperationRegistry::Find("knowledge.unregister");
  const auto unregister_body = OperationInputSchema::Of(unregister).at("properties").at("body");
  Expect(unregister.mcp_exclusion == McpExclusion::kConfirmation &&
             unregister_body.at("required") == nlohmann::json::array({"service_id", "confirm"}) &&
             unregister_body.at("properties").at("confirm").at("type") == "boolean" &&
             unregister_body.at("properties").at("expected_node_name").at("type") == "string" &&
             unregister_body.at("properties").at("expected_updated_at").at("type") == "string",
         "unregister must accept a check with only the service ID and a Boolean confirmation");
  const auto approve =
      OperationInputSchema::Of(*OperationRegistry::Find("skills.version.approve"));
  Expect(approve.at("required") == nlohmann::json::array({"id", "version"}) &&
             approve.at("properties").at("body").at("properties").contains("plane"),
         "an approval can name a plane, and it needs no body");
  const auto goal = OperationInputSchema::ForMcp(*OperationRegistry::Find("office.goals.add"));
  Expect(goal.at("properties").at("body").at("required") == nlohmann::json::array({"text"}) &&
             goal.at("properties").at("body").at("additionalProperties") == false,
         "a goal needs only its text");
  const auto cancel =
      OperationInputSchema::ForMcp(*OperationRegistry::Find("office.goals.cancel"));
  Expect(cancel.at("required") == nlohmann::json::array({"id", "goal_id"}),
         "the end of a goal needs the plane and the goal");
  // A request with another field or without a necessary field reaches the handler.
  const auto retry =
      OperationInputSchema::Of(*OperationRegistry::Find("nodes.assignments.retry"));
  const auto& query = retry.at("properties").at("query");
  Expect(query.at("properties").at("id").at("type") == "string" &&
             query.at("properties").at("id").at("description") == "Necessary. The assignment." &&
             !query.contains("required") && query.at("additionalProperties").at("type") == "string",
         "the schema of the query must describe the fields and refuse none");
}

void TestMcpInputSchema() {
  const auto& apply = *OperationRegistry::Find("knowledge.apply");
  const auto all = OperationInputSchema::Of(apply).at("properties").at("body");
  const auto offered = OperationInputSchema::ForMcp(apply).at("properties").at("body");
  for (const auto* name : {"image", "endpoint_host", "additional_endpoint_hosts"}) {
    Expect(all.at("properties").contains(name) && !offered.at("properties").contains(name),
           std::string("only the CLI has the field ") + name);
  }
  Expect(offered.at("properties").contains("port") && offered.at("additionalProperties") == false,
         "MCP has the other fields of the body and refuses unknown ones");
  const auto& binding = *OperationRegistry::Find("planes.skills.update");
  Expect(OperationInputSchema::Of(binding).dump().contains("allowed_effects") &&
             !OperationInputSchema::ForMcp(binding).dump().contains("allowed_effects"),
         "only a person sets the effects that a plane permits to a skill");
  for (const auto& operation : OperationRegistry::All()) {
    const auto query = OperationInputSchema::ForMcp(operation).at("properties").at("query");
    Expect(query.at("additionalProperties") == false &&
               !query.value("properties", nlohmann::json::object()).contains("artifacts_root"),
           operation.name + " must refuse unknown query fields and the artifacts folder in MCP");
    for (const auto* fields : {&operation.fields, &operation.query}) {
      Expect(std::ranges::none_of(*fields,
                                  [](const auto& field) { return field.required && !field.mcp; }),
             operation.name + " needs a field that MCP does not offer");
    }
  }
}

}  // namespace

int operation_registry_tests() {
  TestEachOperationIsUnique();
  TestWritesAreMarked();
  TestMcpOperations();
  TestInputSchema();
  TestMcpInputSchema();
  std::cout << "operation_registry_tests passed\n";
  return 0;
}
