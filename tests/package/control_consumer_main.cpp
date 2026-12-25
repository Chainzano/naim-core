#include <iostream>

#include "naim/control/infra/controller_time_support.h"
#include "naim/control/plane/plane_schema.h"
#include "naim/control/training/training_workflow_catalog.h"

int main() {
  const auto timestamp =
      naim::controller::ControllerTimeSupport::SqlTimestampAfterSeconds(60);
  const auto& schema = naim::controller::PlaneSchema::Document();
  const auto catalog = naim::controller::TrainingWorkflowCatalog();
  if (timestamp.empty() || !schema.at("properties").contains("plane_name") ||
      catalog.at("blocks").empty()) {
    std::cerr << "installed Naim::Control check failed\n";
    return 1;
  }
  std::cout << "installed Naim::Control without Naim::Api: ok\n";
  return 0;
}
