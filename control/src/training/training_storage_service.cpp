#include "naim/control/auth/auth_support_service.h"
#include "naim/control/training/training_request_credentials.h"
#include "naim/control/training/training_service.h"
#include "naim/control/training/training_storage_lifecycle.h"
#include "naim/http/http_message_support.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>

namespace naim::controller {

std::optional<HttpResponse>
TrainingService::HandleStorage(const std::string &db_path,
                               const HttpRequest &request) const {
  using Json = nlohmann::json;
  const std::string prefix = "/api/v1/training/storage/browse";
  if (request.path.starts_with("/api/v1/training/storage/policy/")) {
    ControllerStore store(db_path);
    const auto principal =
        AuthSupportService().AuthenticateControllerUserSession(store, TrainingRequestCredentials::From(request));
    if (!principal || principal->first.role != "admin")
      return BuildJson(403, {{"message", "Administrator access is required."}});
    const auto node = request.path.substr(
        std::string("/api/v1/training/storage/policy/").size());
    if (!store.LoadRegisteredHost(node))
      return BuildJson(404, {{"message", "Node not found."}});
    if (request.method == "GET")
      return BuildJson(200, {{"policy", TrainingStoragePolicy(store, node)}});
    if (request.method != "PUT")
      return BuildJson(405,
                       {{"message", "Use GET or PUT for storage policy."}});
    try {
      const auto policy = naim::controller::HttpMessageSupport::ParseJsonBody(request);
      ValidateTrainingStoragePolicy(policy);
      store.UpsertControllerSetting("training.storage.policy." + node,
                                    policy.dump());
      if (policy.value("automatic_cleanup", true) == false)
        for (const auto &assignment : store.LoadHostAssignments(
                 node, std::nullopt, "training-cache-trim:" + node))
          if (assignment.status == HostAssignmentStatus::Pending ||
              assignment.status == HostAssignmentStatus::Claimed ||
              assignment.status == HostAssignmentStatus::Held)
            store.UpdateHostAssignmentStatus(
                assignment.id, HostAssignmentStatus::Failed,
                "Automatic cache cleanup was disabled.");
      return BuildJson(200, {{"policy", TrainingStoragePolicy(store, node)}});
    } catch (const std::exception &error) {
      return BuildJson(422, {{"message", error.what()}});
    }
  }
  if (request.path != prefix && !request.path.starts_with(prefix + "/"))
    return std::nullopt;
  try {
    ControllerStore store(db_path);
    if (request.path == prefix) {
      if (request.method != "POST")
        return BuildJson(405, {{"message", "Use POST to browse storage."}});
      const auto body = naim::controller::HttpMessageSupport::ParseJsonBody(request);
      const auto node = body.at("node_name").get<std::string>();
      const auto hosts = store.LoadRegisteredHosts();
      const auto host =
          std::find_if(hosts.begin(), hosts.end(), [&](const auto &host) {
            return host.node_name == node;
          });
      if (host == hosts.end() || host->registration_state != "registered" ||
          (!host->storage_role_enabled && host->derived_role != "storage"))
        throw std::invalid_argument("Choose a registered storage node.");
      if (host->session_state != "connected")
        return BuildJson(409, {{"message", "The storage node is offline."}});
      if (Json::parse(host->capabilities_json)
              .value("runtime_capabilities", Json::object())
              .value("training_storage_browser", 0) < 1)
        return BuildJson(
            409,
            {{"message",
              "Update this node's worker to browse Training source files."}});
      const std::filesystem::path relative(
          body.value("relative_path", std::string{}));
      if (relative.is_absolute() || relative.string().size() > 4096)
        throw std::invalid_argument("Choose a relative storage location.");
      for (const auto &part : relative)
        if (part == ".." || (part != "." && part.string().starts_with('.')))
          throw std::invalid_argument(
              "Choose a visible location inside storage.");
      const auto cursor = body.value("cursor", std::string{});
      if (cursor.size() > 1024)
        throw std::invalid_argument("The directory cursor is too long.");
      HostAssignment assignment;
      assignment.node_name = node;
      assignment.assignment_type = "training-storage-list";
      assignment.plane_name =
          "training-storage:" +
          std::to_string(
              std::chrono::steady_clock::now().time_since_epoch().count());
      assignment.desired_generation = 1;
      assignment.desired_state_json = Json{
          {"relative_path", relative.generic_string()},
          {"cursor", cursor}}.dump();
      store.EnqueueHostAssignments({assignment}, "browse training storage");
      const auto saved =
          store.LoadHostAssignments(node, std::nullopt, assignment.plane_name);
      return BuildJson(
          202, {{"assignment_id", saved.back().id}, {"status", "pending"}});
    }
    if (request.method != "GET")
      return BuildJson(405,
                       {{"message", "Use GET to read a storage listing."}});
    const auto id = request.path.substr(prefix.size() + 1);
    if (id.empty() || id.size() > 10 ||
        !std::all_of(id.begin(), id.end(),
                     [](unsigned char ch) { return std::isdigit(ch); }))
      throw std::invalid_argument("Choose a valid storage listing.");
    const auto assignment = store.LoadHostAssignment(std::stoi(id));
    if (!assignment || assignment->assignment_type != "training-storage-list")
      return BuildJson(404, {{"message", "Storage listing not found."}});
    const auto progress =
        Json::parse(assignment->progress_json, nullptr, false);
    const auto report = progress.is_object()
                            ? progress.value("report", Json::object())
                            : Json::object();
    return BuildJson(200,
                     {{"status", ToString(assignment->status)},
                      {"node_name", assignment->node_name},
                      {"message", assignment->status_message},
                      {"listing", report.value("listing", Json(nullptr))}});
  } catch (const std::exception &error) {
    return BuildJson(422, {{"message", error.what()}});
  }
}

} // namespace naim::controller
