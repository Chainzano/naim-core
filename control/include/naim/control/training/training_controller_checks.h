#pragma once

#include <functional>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>

namespace naim {
class ControllerStore;
}
namespace naim::controller {
nlohmann::json TrainingGraphExecutors(ControllerStore &store);
void ValidateTrainingControllerCheckTarget(ControllerStore &store,
                                           const nlohmann::json &spec);

class TrainingControllerUnavailable : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};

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
  nlohmann::json Inspect(const nlohmann::json &spec);
  nlohmann::json Cancel(const nlohmann::json &spec);
  nlohmann::json WorkerInputs(const std::string &node, int assignment_id,
                              const nlohmann::json &request);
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
  nlohmann::json InputSources(const nlohmann::json &peer,
                              const nlohmann::json &message);
  nlohmann::json InputTicket(const nlohmann::json &peer,
                             const nlohmann::json &message);
  nlohmann::json Stop(const nlohmann::json &peer,
                      const nlohmann::json &message);
  nlohmann::json Budget(const nlohmann::json &peer,
                        const nlohmann::json &message);
};
} // namespace naim::controller
