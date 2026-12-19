#pragma once

#include <vector>

#include "naim/operations/operation.h"

namespace naim::operations {

// Chat, sessions, program skills and subject memory of a plane.
class ChatOperations final {
 public:
  static std::vector<Operation> List();

 private:
  // The fields of each chat completion.
  static std::vector<OperationField> ChatFields();
  // How the model samples and reasons.
  static std::vector<OperationField> GenerationFields();
  // A chat completion that can use the history of a session.
  static std::vector<OperationField> ConversationFields();
  // The messages are the complete context.
  static std::vector<OperationField> ProvidedContextFields();
};

}  // namespace naim::operations
