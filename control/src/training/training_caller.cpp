#include "naim/control/training/training_caller.h"

#include <stdexcept>
#include <utility>

namespace naim::controller {

TrainingCaller::TrainingCaller(std::optional<AuthCredentials> credentials, std::string component)
    : credentials_(std::move(credentials)), component_(std::move(component)) {}

TrainingCaller TrainingCaller::Request(AuthCredentials credentials) {
  return TrainingCaller(std::move(credentials), {});
}

TrainingCaller TrainingCaller::Component(std::string name) {
  if (name.empty()) {
    throw std::invalid_argument("A Training component caller needs a name.");
  }
  return TrainingCaller(std::nullopt, std::move(name));
}

const std::optional<AuthCredentials>& TrainingCaller::credentials() const {
  return credentials_;
}

const std::string& TrainingCaller::component() const {
  return component_;
}

}  // namespace naim::controller
