#include "naim/operations/operation_registry.h"

#include <algorithm>
#include <iterator>

#include "naim/operations/access_operations.h"
#include "naim/operations/bundle_operations.h"
#include "naim/operations/campus_operations.h"
#include "naim/operations/chat_operations.h"
#include "naim/operations/delegation_operations.h"
#include "naim/operations/event_operations.h"
#include "naim/operations/key_operations.h"
#include "naim/operations/knowledge_operations.h"
#include "naim/operations/maglev_operations.h"
#include "naim/operations/model_operations.h"
#include "naim/operations/node_operations.h"
#include "naim/operations/notification_operations.h"
#include "naim/operations/office_operations.h"
#include "naim/operations/plane_operations.h"
#include "naim/operations/plane_service_operations.h"
#include "naim/operations/plane_skill_operations.h"
#include "naim/operations/scheduler_operations.h"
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
                      EventOperations::List(),
                      AccessOperations::List(),
                      KeyOperations::List(),
                      NodeOperations::List(),
                      PlaneSkillOperations::List(),
                      ChatOperations::List(),
                      OfficeOperations::List(),
                      PlaneServiceOperations::List(),
                      CampusOperations::List(),
                      SchedulerOperations::List(),
                      BundleOperations::List(),
                      DelegationOperations::List(),
                      NotificationOperations::List(),
                      MaglevOperations::List()}) {
    std::ranges::move(module, std::back_inserter(operations));
  }
  return operations;
}

}  // namespace naim::operations
