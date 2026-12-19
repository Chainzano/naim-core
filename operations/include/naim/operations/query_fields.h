#pragma once

#include <string>
#include <vector>

#include "naim/operations/operation_field.h"

namespace naim::operations {

// Fields of the query that more than one operation has.
class QueryFields final {
 public:
  static OperationField ArtifactsRoot();
  static OperationField Bundle();
  static OperationField Category();
  static OperationField ChatSession();
  static OperationField KnowledgeService();
  static OperationField Node();
  static OperationField Plane();
  static OperationField StaleAfter();
  static OperationField Worker();
  // A page of the records of a training job.
  static std::vector<OperationField> TrainingProgress();
};

}  // namespace naim::operations
