#include "naim/operations/operation_registry.h"

#include <algorithm>
#include <iterator>

#include "naim/operations/event_operations.h"
#include "naim/operations/knowledge_operations.h"
#include "naim/operations/model_operations.h"
#include "naim/operations/plane_operations.h"
#include "naim/operations/skill_operations.h"
#include "naim/operations/storage_operations.h"
#include "naim/operations/system_operations.h"
#include "naim/operations/training_operations.h"

namespace naim::operations {

const std::vector<Operation>& OperationRegistry::All() {
  static const std::vector<Operation> operations = Collect();
  return operations;
}

const Operation* OperationRegistry::Find(std::string_view name) {
  const auto& operations = All();
  const auto found = std::ranges::find(operations, name, &Operation::name);
  return found == operations.end() ? nullptr : &*found;
}

std::vector<Operation> OperationRegistry::Collect() {
  std::vector<Operation> operations;
  for (auto module : {SystemOperations::List(),
                      PlaneOperations::List(),
                      ModelOperations::List(),
                      TrainingOperations::List(),
                      StorageOperations::List(),
                      KnowledgeOperations::List(),
                      SkillOperations::List(),
                      EventOperations::List()}) {
    std::ranges::move(module, std::back_inserter(operations));
  }
  return operations;
}

}  // namespace naim::operations
