#include "naim/operations/query_fields.h"

namespace naim::operations {

OperationField QueryFields::ArtifactsRoot() {
  return OperationField::NotForMcp(
      "artifacts_root", "string",
      "The artifacts folder on the controller. Default: the folder of the controller.");
}

OperationField QueryFields::Bundle() {
  return OperationField::Required("bundle", "string", "The bundle folder on the controller.");
}

OperationField QueryFields::Category() {
  return OperationField::Optional("category", "string", "Only this category.");
}

OperationField QueryFields::ChatSession() {
  return OperationField::Optional("session_id", "string", "The chat session of the call.");
}

OperationField QueryFields::KnowledgeService() {
  return OperationField::Optional("service_id", "string",
                                  "The Knowledge Vault. Default: kv_default.");
}

OperationField QueryFields::Node() {
  return OperationField::Optional("node", "string", "Only this node.");
}

OperationField QueryFields::Plane() {
  return OperationField::Optional("plane", "string", "Only this plane.");
}

OperationField QueryFields::StaleAfter() {
  return OperationField::Optional("stale_after", "integer",
                                  "A node is stale after this number of seconds without a report. "
                                  "Default: 300.");
}

OperationField QueryFields::Worker() {
  return OperationField::Optional("worker", "string", "Only this worker.");
}

std::vector<OperationField> QueryFields::TrainingProgress() {
  return {OperationField::Optional("after", "integer",
                                   "Only entries after this sequence. Not with a mode."),
          OperationField::Optional("limit", "integer",
                                   "The largest number of entries, up to 1000. Default: 200."),
          OperationField::Optional("mode", "string",
                                   "tail: the last entries. sample: entries of the full time.")};
}

}  // namespace naim::operations
