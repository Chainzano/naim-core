#include "training/training_service.h"

#include <chrono>

int training_storage_tests() {
  using Json = nlohmann::json;
  const auto root =
      std::filesystem::temp_directory_path() /
      ("naim-storage-api-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(root);
  const auto db = (root / "controller.sqlite").string();
  const auto check = [](bool passed, const char *message) {
    if (!passed)
      throw std::runtime_error(message);
  };
  try {
    naim::ControllerStore store(db);
    store.Initialize();
    naim::RegisteredHostRecord host;
    host.node_name = "store01";
    host.registration_state = "registered";
    host.session_state = "connected";
    host.storage_role_enabled = true;
    store.UpsertRegisteredHost(host);
    naim::controller::ControllerRequestSupport support;
    naim::controller::TrainingService service(support);
    const auto call = [&](const std::string &method, const std::string &suffix,
                          const Json &body = Json::object()) {
      HttpRequest request;
      request.method = method;
      request.path = "/api/v1/training/storage/browse" + suffix;
      request.body = body.dump();
      const auto response = service.HandleRequest(db, root.string(), request);
      check(response.has_value(), "storage request was not routed");
      return *response;
    };
    const auto queued =
        call("POST", "",
             {{"node_name", "store01"}, {"relative_path", "training/data"}});
    check(queued.status_code == 202, "storage listing was not queued");
    const auto id = Json::parse(queued.body).at("assignment_id").get<int>();
    const auto assignment = store.LoadHostAssignment(id);
    check(assignment &&
              assignment->assignment_type == "training-storage-list" &&
              assignment->node_name == "store01",
          "storage listing changed worker ownership");
    check(call("GET", "/" + std::to_string(id)).status_code == 200,
          "queued storage listing was not readable");
    const auto claimed = store.ClaimNextHostAssignment("store01");
    check(claimed && claimed->id == id, "the storage worker could not claim its listing");
    check(store.UpdateHostAssignmentProgress(
        id, Json{{"report",
                  {{"listing",
                    {{"entries", Json::array()},
                     {"path", "/storage/training/data"}}}}}}
                .dump()), "the claimed storage listing rejected its progress");
    check(Json::parse(call("GET", "/" + std::to_string(id)).body)
                  .at("listing")
                  .at("path") == "/storage/training/data",
          "storage listing result was not returned");
    for (const auto &relative : {"../outside", "/etc", ".private"})
      check(call("POST", "",
                 {{"node_name", "store01"}, {"relative_path", relative}})
                    .status_code == 422,
            "storage API accepted an invalid path");
    check(call("POST", "", {{"node_name", "missing"}}).status_code == 422,
          "storage API accepted an unavailable node");
    host.session_state = "disconnected";
    store.UpsertRegisteredHost(host);
    check(call("POST", "", {{"node_name", "store01"}}).status_code == 409,
          "storage API queued work on an offline node");
  } catch (...) {
    std::filesystem::remove_all(root);
    throw;
  }
  std::filesystem::remove_all(root);
  return 0;
}
