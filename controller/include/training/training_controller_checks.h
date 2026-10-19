#pragma once

#include <functional>
#include <nlohmann/json.hpp>
#include <string>

namespace naim::controller {

// The target owns its worker and assignment IDs. The source owns the budget.
class TrainingControllerChecks {
public:
  using Exchange = std::function<nlohmann::json(const std::string &,
                                                const nlohmann::json &)>;
  TrainingControllerChecks(std::string database, std::string artifacts,
                           Exchange exchange = {});

  nlohmann::json Receive(const nlohmann::json &peer,
                         const nlohmann::json &message);
  nlohmann::json Dispatch(const nlohmann::json &spec);
  nlohmann::json Cancel(const nlohmann::json &spec);
  nlohmann::json WorkerBudget(const std::string &node, int assignment_id,
                              const nlohmann::json &request);

private:
  std::string database_, artifacts_;
  Exchange exchange_;
  nlohmann::json Prepare(const nlohmann::json &peer,
                         const nlohmann::json &message);
  nlohmann::json Commit(const nlohmann::json &peer,
                        const nlohmann::json &message);
  nlohmann::json Status(const nlohmann::json &peer,
                        const nlohmann::json &message);
  nlohmann::json Stop(const nlohmann::json &peer,
                      const nlohmann::json &message);
  nlohmann::json Budget(const nlohmann::json &peer,
                        const nlohmann::json &message);
};
} // namespace naim::controller
