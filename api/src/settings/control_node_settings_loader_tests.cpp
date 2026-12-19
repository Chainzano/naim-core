#include "naim/api/settings/control_node_settings_loader.h"

#include <iostream>
#include <stdexcept>
#include <string>

namespace {

using naim::Environment;
using naim::controller::ControlNodeSettings;
using naim::controller::ControlNodeSettingsLoader;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("control_node_settings_loader_tests: " + message);
  }
}

ControlNodeSettings Load(const Environment& environment) {
  const ControlNodeSettingsLoader loader(environment);
  auto settings = loader.Load();
  settings.control.telemetry = loader.Telemetry();
  return settings;
}

void TestDefaults() {
  // An empty variable has the same effect as no variable.
  for (const auto& environment :
       {Environment({}), Environment({{"NAIM_WEBAUTHN_RP_NAME", ""},
                                      {"NAIM_PUBLIC_BASE_PATH", ""},
                                      {"NAIM_MCP_SKILL_ARCHIVE", ""},
                                      {"NAIM_SKILL_AUTHORING_WORKERS", ""},
                                      {"NAIM_TELEMETRY_STREAM_BATCH_LIMIT", ""},
                                      {"NAIM_EVENT_LOG_RETENTION_CAPACITY", ""}})}) {
    const auto settings = Load(environment);
    const ControlNodeSettings defaults;
    Expect(settings.sign_in.rp_name == "naim-node" && settings.sign_in.base_path == "/" &&
               !settings.sign_in.trust_proxy_headers,
           "wrong defaults of the sign-in");
    Expect(settings.mcp.skill_archive == "/runtime/mcp/naim-mcp.zip", "wrong skill archive");
    Expect(settings.control.skills.authoring_workers == 1 &&
               settings.control.retention.events == 250000 &&
               settings.control.retention.proxy_assignments == 10000 &&
               settings.control.telemetry.retention.stream_batch_limit ==
                   defaults.control.telemetry.retention.stream_batch_limit,
           "wrong defaults of the numbers");
    Expect(settings.control.links.Invite("token").empty() &&
               settings.control.knowledge.image == defaults.control.knowledge.image &&
               settings.control.models.library_roots.empty(),
           "a value without a variable");
  }
}

void TestValues() {
  const auto settings = Load(Environment({
      {"NAIM_HOSTD_NODE_NAME", "node-a"},
      {"NAIM_CONTROLLER_DIRECT_RUNTIME_ROUTES", "node-b=10.0.0.2"},
      {"NAIM_PUBLIC_URL", "https://naim.example/"},
      {"NAIM_LOGIN_LINK_PATH", "/login#{}"},
      {"NAIM_WEBAUTHN_ORIGIN", "https://naim.example"},
      {"NAIM_TRUST_PROXY_HEADERS", "TRUE"},
      {"NAIM_MCP_ALLOWED_HOSTS", "mcp.example"},
      {"NAIM_MODEL_LIBRARY_PYTHON", "/python"},
      {"NAIM_LLAMA_CPP_PYTHON", "/image/python"},
      {"NAIM_LLAMA_CPP_QUANTIZE", "/image/quantize"},
      {"NAIM_NODE_MODEL_LIBRARY_ROOTS", "/a:/b;;/c"},
      {"NAIM_TELEMETRY_HOT_HISTORY_CAPACITY", "7"},
      {"NAIM_TELEMETRY_QUEUE_WARNING_MS", "9"},
      {"NAIM_PROXY_ASSIGNMENT_RETENTION_CAPACITY", "wrong"},
      {"NAIM_EVENT_LOG_RETENTION_CAPACITY", "5000"},
      {"NAIM_SKILL_AUTHORING_WORKERS", "99"},
      {"NAIM_TRAINING_STORAGE_AUTOMATION", "preview"},
      {"NAIM_MANAGED_OPERATIONS_URL", "http://127.0.0.1:1"},
      {"NAIM_KNOWLEDGE_IMAGE", "knowledge:1"},
      {"HF_HOME", "/hf"},
  }));
  const auto& control = settings.control;
  Expect(control.node_names.Contains("node-a") &&
             control.direct_runtime.HostOf("node-b") == "10.0.0.2",
         "wrong nodes");
  Expect(control.links.Login("x") == "https://naim.example/login#x", "wrong public link");
  Expect(settings.sign_in.origin == "https://naim.example" &&
             settings.sign_in.trust_proxy_headers && settings.mcp.allowed_hosts == "mcp.example",
         "wrong settings of the callers");
  Expect(control.models.python == "/python" && control.models.quantize == "/image/quantize" &&
             control.models.library_roots == std::vector<std::string>{"/a", "/b", "/c"},
         "wrong model tools");
  Expect(control.telemetry.retention.hot_history_capacity == 7 &&
             control.telemetry.thresholds.queue_warning_ms == 9 &&
             control.retention.proxy_assignments == 10000 && control.retention.events == 5000 &&
             control.skills.authoring_workers == 8,
         "wrong numbers");
  Expect(control.training.storage_automation_preview && control.knowledge.image == "knowledge:1" &&
             control.hugging_face.home == "/hf" &&
             settings.managed_operations.url == "http://127.0.0.1:1",
         "a value is lost");
  for (const auto* too_large : {"2147483648", "99999999999999999999"}) {
    const auto retention =
        Load(Environment({{"NAIM_PROXY_ASSIGNMENT_RETENTION_CAPACITY", too_large},
                          {"NAIM_EVENT_LOG_RETENTION_CAPACITY", "2147483648"}}))
            .control.retention;
    Expect(retention.proxy_assignments == 10000 && retention.events == 2147483648,
           "wrong limit of the retention");
  }
  // A program without telemetry does not see the wrong number.
  const Environment wrong({{"NAIM_TELEMETRY_WARM_BUCKET_MS", "wrong"}});
  (void)ControlNodeSettingsLoader(wrong).Load();
  bool refused = false;
  try {
    (void)ControlNodeSettingsLoader(wrong).Telemetry();
  } catch (const std::invalid_argument& error) {
    refused = std::string(error.what()).contains("NAIM_TELEMETRY_WARM_BUCKET_MS");
  }
  Expect(refused, "a wrong number is accepted");
}

void TestEnvironment() {
  Environment environment({{"A", "a"}, {"EMPTY", ""}});
  environment.SetDefault("A", "b");
  environment.SetDefault("EMPTY", "b");
  environment.SetDefault("B", "b");
  Expect(environment.Text("A") == "a" && environment.Find("EMPTY") == "" &&
             environment.Text("EMPTY", "c") == "c" && environment.Text("B") == "b",
         "a default replaces a value");
  environment.Set("A", "c");
  environment.Remove("B");
  Expect(environment.Text("A") == "c" && !environment.Find("B"), "a change is lost");
  Expect(!environment.Find("PATH") && Environment::OfProcess().Find("PATH"),
         "wrong variables of the process");
}

}  // namespace

int control_node_settings_loader_tests() {
  TestDefaults();
  TestValues();
  TestEnvironment();
  std::cout << "control node settings loader tests passed\n";
  return 0;
}
