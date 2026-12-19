#include "naim/operations/notification_operations.h"

#include "naim/operations/mcp_exclusion.h"

namespace naim::operations {

std::vector<Operation> NotificationOperations::List() {
  return {
      {.name = "notifications.email.read",
       .module = "notifications",
       .method = "GET",
       .path = "/api/v1/me/notifications/email",
       .description = "Read the email notification settings of the user.",
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "notifications.email.update",
       .module = "notifications",
       .method = "PUT",
       .path = "/api/v1/me/notifications/email",
       .description = "Change the email notification settings of the user.",
       .apply = true,
       .body = true,
       .fields = {OperationField::Optional("email", "string", "The address for the messages."),
                  OperationField::Optional("enabled", "boolean", "true: send messages."),
                  {.name = "event_types",
                   .type = "array",
                   .help = "The types from notifications.email.catalog.",
                   .required = false,
                   .items = "string"},
                  {.name = "severities",
                   .type = "array",
                   .help = "The severities from notifications.email.catalog.",
                   .required = false,
                   .items = "string"},
                  OperationField::Optional("recoveries", "boolean",
                                           "true: also tell when a problem ends.")},
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "notifications.email.catalog",
       .module = "notifications",
       .method = "GET",
       .path = "/api/v1/me/notifications/email/catalog",
       .description = "List the events that can send an email.",
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "notifications.email.deliveries",
       .module = "notifications",
       .method = "GET",
       .path = "/api/v1/me/notifications/email/deliveries",
       .description = "List the sent emails.",
       .mcp_exclusion = McpExclusion::kNoModule},
      {.name = "notifications.email.test",
       .module = "notifications",
       .method = "POST",
       .path = "/api/v1/me/notifications/email/test",
       .description = "Send a test email.",
       .apply = true,
       .mcp_exclusion = McpExclusion::kNoModule},
  };
}

}  // namespace naim::operations
