#include "web/web_ui_service.h"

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
  } catch (...) {
    std::error_code error;
    std::filesystem::remove_all(root, error);
    throw;
  }
  std::error_code error;
  std::filesystem::remove_all(root, error);
  return 0;
}
