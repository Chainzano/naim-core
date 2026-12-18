#include "naim/control/web/web_ui_service.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::string ReadText(const std::filesystem::path& path) {
  std::ifstream input(path);
  std::ostringstream content;
  content << input.rdbuf();
  return content.str();
}

void SetEnv(const char* name, const char* value) {
#if defined(_WIN32)
  _putenv_s(name, value == nullptr ? "" : value);
#else
  if (value == nullptr) {
    unsetenv(name);
  } else {
    setenv(name, value, 1);
  }
#endif
}

// NAIM_MCP_IMAGE adds the MCP adapter next to the Web UI, and the Web UI
// routes /mcp to it. NAIM_PUBLIC_URL gives the allowed host and origin.
void TestMcpSidecar(const std::filesystem::path& root,
                    naim::controller::WebUiService& service) {
  SetEnv("NAIM_MCP_IMAGE", "registry.invalid/naim/mcp:check");
  SetEnv("NAIM_PUBLIC_URL", "https://naim-box.local/");
  const int result = service.Ensure((root / "mcp-ui").string(), 18081,
                                    "http://10.101.22.19:18080",
                                    naim::controller::WebUiComposeMode::Skip);
  SetEnv("NAIM_MCP_IMAGE", nullptr);
  SetEnv("NAIM_PUBLIC_URL", nullptr);
  Expect(result == 0, "web UI compose with MCP should succeed");
  const std::string compose = ReadText(root / "mcp-ui" / "docker-compose.yml");
  Expect(compose.find("NAIM_MCP_UPSTREAM: \"naim-mcp:18085\"") != std::string::npos,
         "the Web UI must route /mcp to the MCP adapter");
  Expect(compose.find("  naim-mcp:\n    image: \"registry.invalid/naim/mcp:check\"") !=
             std::string::npos,
         "the MCP adapter must use the configured image");
  Expect(compose.find("NAIM_MCP_ALLOWED_HOSTS: \"naim-box.local,localhost,127.0.0.1\"") !=
             std::string::npos,
         "the MCP adapter must accept the public host name");
  Expect(compose.find("NAIM_MCP_ALLOWED_ORIGINS: \"https://naim-box.local\"") !=
             std::string::npos,
         "the MCP adapter must accept only the public origin");
  Expect(compose.find("NAIM_CONTROLLER_UPSTREAM: \"http://10.101.22.19:18080\"") !=
             std::string::npos,
         "the MCP adapter must call the controller upstream");
  Expect(compose.find("\"127.0.0.1:18085:18085\"") != std::string::npos &&
             compose.find("read_only: true") != std::string::npos &&
             compose.find("- ALL") != std::string::npos,
         "the MCP adapter must be read-only, without capabilities, on loopback");
}

}  // namespace

int web_ui_service_tests() {
  const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
  const auto root = std::filesystem::temp_directory_path() /
                    ("naim-web-ui-service-tests-" + std::to_string(suffix));
  std::filesystem::create_directories(root);
  try {
    naim::controller::WebUiService service(
        (root / "controller.sqlite").string(),
        [](naim::ControllerStore&,
           const std::string&,
           const std::string&,
           const nlohmann::json&) {});
    const std::string injected =
        "http://127.0.0.1:18080\n    privileged: true\n    #";
    Expect(
        service.Ensure(
            (root / "web-ui").string(),
            18081,
            injected,
            naim::controller::WebUiComposeMode::Skip) == 0,
        "web UI compose materialization should succeed");
    const std::string compose = ReadText(root / "web-ui" / "docker-compose.yml");
    if (const char* image = std::getenv("NAIM_WEB_UI_IMAGE");
        image != nullptr && *image != '\0') {
      Expect(compose.find("image: " + nlohmann::json(image).dump()) != std::string::npos,
             "controller startup must keep the configured Web UI image");
    }
    Expect(
        compose.find("logging:\n      driver: \"local\"\n") != std::string::npos &&
            compose.find("max-size: \"20m\"") != std::string::npos &&
            compose.find("max-file: \"5\"") != std::string::npos,
        "web UI should use bounded container logging by default");
    Expect(
        compose.find("NAIM_CONTROLLER_UPSTREAM: \"http://127.0.0.1:18080\\n") !=
            std::string::npos,
        "controller upstream must be encoded as a single YAML scalar");
    Expect(
        compose.find("\n    privileged: true\n") == std::string::npos,
        "controller upstream must not inject compose properties");
    Expect(
        compose.find("no-new-privileges:true") != std::string::npos,
        "web UI container must prevent privilege escalation");
    Expect(
        compose.find("apparmor=unconfined") == std::string::npos,
        "web UI container must not disable AppArmor");
    if (std::getenv("NAIM_MCP_IMAGE") == nullptr) {
      Expect(compose.find("naim-mcp") == std::string::npos,
             "without NAIM_MCP_IMAGE the Web UI compose has no MCP adapter");
    }
    TestMcpSidecar(root, service);
  } catch (...) {
    std::error_code error;
    std::filesystem::remove_all(root, error);
    throw;
  }
  std::error_code error;
  std::filesystem::remove_all(root, error);
  return 0;
}
