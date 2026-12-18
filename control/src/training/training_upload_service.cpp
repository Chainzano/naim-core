#include "naim/control/auth/auth_support_service.h"
#include "naim/control/training/training_request_credentials.h"
#include "naim/control/training/training_service.h"
#include "naim/control/training/training_uploads.h"
#include "naim/http/http_message_support.h"

namespace naim::controller {
std::optional<HttpResponse> TrainingService::HandleUploads(
    const std::string& db_path, const HttpRequest& request) const {
  using Json = nlohmann::json;
  const std::string prefix = "/api/v1/training/uploads";
  if (request.path != prefix && !request.path.starts_with(prefix + "/"))
    return std::nullopt;
  try {
    ControllerStore store(db_path);
    const auto user = AuthSupportService().AuthenticateControllerUserSession(store, TrainingRequestCredentials::From(request));
    if (!user || (user->first.role != "admin" && user->first.role != "training_operator"))
      return BuildJson(403, {{"message", "Sign in as a Training operator to upload files."}});
    TrainingUploads uploads(store, db_path);
    const auto body = request.method == "POST" ? naim::controller::HttpMessageSupport::ParseJsonBody(request) : Json::object();
    if (request.path == prefix) {
      if (request.method == "GET") return BuildJson(200, {{"uploads", uploads.List(user->first.id, false)}});
      if (request.method == "POST") return BuildJson(201, {{"upload", uploads.Create(user->first.id, body)}});
      return BuildJson(405, {{"message", "Use GET to list uploads or POST to create one."}});
    }
    auto suffix = request.path.substr(prefix.size() + 1);
    const auto separator = suffix.find('/');
    const auto id = suffix.substr(0, separator);
    if (separator == std::string::npos && request.method == "GET")
      return BuildJson(200, {{"upload", uploads.Read(user->first.id, user->first.role == "admin", id)}});
    if (separator == std::string::npos && request.method == "DELETE")
      return BuildJson(200, {{"upload", uploads.Command(user->first.id, user->first.role == "admin", id, "cancel", body)}});
    if (separator != std::string::npos && request.method == "POST")
      return BuildJson(200, {{"upload", uploads.Command(user->first.id, user->first.role == "admin", id, suffix.substr(separator + 1), body)}});
    return BuildJson(405, {{"message", "Use a supported upload action."}});
  } catch (const Json::exception&) {
    return BuildJson(422, {{"message", "Complete the required upload fields."}});
  } catch (const std::out_of_range&) {
    return BuildJson(404, {{"message", "Upload not found or required fields are missing."}});
  } catch (const std::invalid_argument& error) {
    return BuildJson(422, {{"message", error.what()}});
  } catch (const std::logic_error& error) {
    return BuildJson(409, {{"message", error.what()}});
  } catch (const std::exception& error) {
    return BuildJson(500, {{"message", error.what()}});
  }
}
}  // namespace naim::controller
