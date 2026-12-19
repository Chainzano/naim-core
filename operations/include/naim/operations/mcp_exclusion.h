#pragma once

namespace naim::operations {

// The reasons why MCP does not offer an operation. A missing review is not a
// reason.
struct McpExclusion final {
  static constexpr const char* kApplication =
      "An application uses the operation with its own identity for its users or devices. An MCP "
      "key acts only for its owner.";
  static constexpr const char* kConfirmation =
      "The operation belongs to a confirmation that only a person gives, or it removes a "
      "confirmation step.";
  static constexpr const char* kContact =
      "The operation changes the address for the messages to a person, or it sends a message to "
      "this address. Only this person does this.";
  static constexpr const char* kCredentials =
      "The operation manages or shows users, service accounts, sessions, keys or secrets. Only a "
      "person does this.";
  static constexpr const char* kFileAccess =
      "The operation opens a file at any path on the controller or on a node, or it shows the "
      "content of such a file. MCP offers the registered models and datasets.";
  static constexpr const char* kForwarded =
      "Another service defines the routes below this prefix. The operation has no input schema.";
  static constexpr const char* kHiddenValues =
      "An MCP client does not see the credentials of a plane, so a complete new state would delete "
      "them. Use planes.update.";
  static constexpr const char* kNoGpuBudget =
      "The operation is for training outside a workflow. Such training has no shared GPU budget, "
      "so the GPU allowance of an MCP key cannot limit it.";
  static constexpr const char* kStream =
      "An MCP call has one answer. It cannot keep a stream open.";
  static constexpr const char* kTransfer =
      "The operation sends or gives a file or plain text, or it is a step of such a transfer. An "
      "MCP call has only JSON.";
  static constexpr const char* kTrust =
      "The operation belongs to the trust in other controllers, in services or in the software of "
      "the nodes. Only an administrator does this, in a personal session.";
};

}  // namespace naim::operations
