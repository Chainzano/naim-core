#pragma once

#include <string>

#include "naim/control/settings/controller_node_names.h"
#include "naim/control/settings/direct_runtime_routes.h"
#include "naim/control/settings/model_tool_settings.h"
#include "naim/control/settings/public_links.h"
#include "naim/control/telemetry/telemetry_settings.h"
#include "naim/settings/compose_settings.h"
#include "naim/settings/hugging_face_settings.h"
#include "naim/state/retention_settings.h"

namespace naim::controller {

// Where the dashboard finds the servers of the control node. Empty: not shown.
struct UpstreamSettings {
  std::string admin;
  std::string internal;
  // A Skills Factory in another process.
  std::string skills_factory;
};

struct KnowledgeSettings {
  // The file with the service token of the Knowledge Vault.
  std::string token_file;
  std::string image = "registry.example.org/naim/knowledge-runtime:latest";
};

struct MailSettings {
  // Without it the control node sends no email.
  std::string smtp_file;
};

struct SkillSettings {
  // The service that checks and tests a skill package. The token is a secret.
  std::string runner_url;
  std::string runner_token;
  // The number of skills that a model writes at the same time, 0 to 8.
  int authoring_workers = 1;
};

struct TrainingSettings {
  // Only a plan of the storage release, without its start.
  bool storage_automation_preview = false;
};

// What the services of the control node get from the program. A service keeps a
// reference: the settings must live as long as the control node.
struct ControlSettings {
  ControllerNodeNames node_names;
  UpstreamSettings upstreams;
  DirectRuntimeRoutes direct_runtime;
  PublicLinks links;
  KnowledgeSettings knowledge;
  HuggingFaceSettings hugging_face;
  ModelToolSettings models;
  ComposeSettings compose;
  MailSettings mail;
  TelemetrySettings telemetry;
  RetentionSettings retention;
  SkillSettings skills;
  TrainingSettings training;
};

}  // namespace naim::controller
