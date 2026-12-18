#include "naim/control/training/training_credentials.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/training/training_ownership.h"
#include "naim/control/training/training_service.h"
#include "naim/http/http_message_support.h"
#include "naim/runtime/hugging_face_auth.h"
#include "naim/security/crypto_utils.h"

#include <algorithm>
#include <filesystem>
#include <regex>
#include <vector>

namespace naim::controller {
namespace {
using Json = nlohmann::json;
constexpr auto setting = "training.credentials.v1";
Json Profiles(ControllerStore &store) {
  auto values =
      Json::parse(store.LoadControllerSetting(setting).value_or("[]"));
  if (!values.is_array() || values.size() > 100)
    throw std::invalid_argument("The Training credential registry is invalid.");
  return values;
}
Json PublicProfile(const Json &value) {
  Json result = Json::object();
  for (const auto *key : {"id", "label", "node_name", "kind", "source_scope",
                          "endpoint_url", "key_fingerprint", "updated_at"})
    if (value.contains(key))
      result[key] = value.at(key);
  return result;
}
} // namespace

nlohmann::json TrainingCredentialProfiles(ControllerStore &store) {
  auto result = Json::array();
  for (const auto &profile : Profiles(store))
    result.push_back(PublicProfile(profile));
  return result;
}

nlohmann::json SaveTrainingCredentialProfile(ControllerStore &store,
                                             const Json &input) {
  const auto id = input.at("id").get<std::string>();
  const auto label = input.at("label").get<std::string>();
  const auto node = input.at("node_name").get<std::string>();
  const auto kind = input.at("kind").get<std::string>();
  const auto scope = input.at("source_scope").get<std::string>();
  const auto endpoint = input.value("endpoint_url", std::string{});
  if (!std::regex_match(id, std::regex("[a-z0-9][a-z0-9._-]{0,63}")) ||
      label.empty() || label.size() > 120)
    throw std::invalid_argument("Use a short profile ID and name.");
  if (scope.empty() || scope.size() > 2048 ||
      scope.find_first_of("?#@\\") != std::string::npos)
    throw std::invalid_argument(
        "Set the repository or S3 source allowed to use this credential.");
  if (kind != "huggingface" && kind != "s3")
    throw std::invalid_argument("Choose Hugging Face or S3 credentials.");
  if (kind == "huggingface" &&
      !std::regex_match(
          scope,
          std::regex(
              "[A-Za-z0-9][A-Za-z0-9_.-]*/([A-Za-z0-9][A-Za-z0-9_.-]*)?")))
    throw std::invalid_argument(
        "Use an exact owner/repository or an owner/ prefix.");
  if (kind == "s3" &&
      !std::regex_match(scope,
                        std::regex("s3://[A-Za-z0-9][A-Za-z0-9._-]*(/.*)?")))
    throw std::invalid_argument("Use an s3://bucket/path scope.");
  for (const auto &part : std::filesystem::path(scope))
    if (part == "..")
      throw std::invalid_argument(
          "Use a credential scope without parent path segments.");
  if (!endpoint.empty() && ((!endpoint.starts_with("https://") &&
                             !endpoint.starts_with("http://")) ||
                            endpoint.find_first_of("?#@") != std::string::npos))
    throw std::invalid_argument(
        "Use an HTTP or HTTPS S3 endpoint without login details.");
  const auto host = store.LoadRegisteredHost(node);
  if (!host || host->registration_state != "registered" ||
      host->public_key_base64.empty())
    throw std::invalid_argument("Choose a registered node with a signing key.");
  auto secret = input.value("credentials", Json::object());
  if (kind == "huggingface" &&
      input.value("use_saved_huggingface_login", false)) {
    const auto token = naim::ReadHuggingFaceToken();
    if (!token)
      throw std::invalid_argument("Set a Hugging Face login in Model Library "
                                  "first, or supply a profile token.");
    secret = {{"token", *token}};
  }
  if (!secret.is_object() || secret.dump().size() > 32768)
    throw std::invalid_argument(
        "Supply a credential object smaller than 32 KiB.");
  const auto names =
      kind == "huggingface"
          ? std::vector<std::string>{"token"}
          : std::vector<std::string>{"access_key_id", "secret_access_key",
                                     "session_token"};
  for (auto field = secret.begin(); field != secret.end(); ++field)
    if (std::find(names.begin(), names.end(), field.key()) == names.end() ||
        !field.value().is_string())
      throw std::invalid_argument(
          "Use only the credential fields for this source type.");
  for (const auto &key :
       kind == "huggingface"
           ? std::vector<std::string>{"token"}
           : std::vector<std::string>{"access_key_id", "secret_access_key"})
    if (!secret.contains(key) || secret.at(key).get<std::string>().empty())
      throw std::invalid_argument("Complete the required credential fields.");
  Json profile = {{"id", id},
                  {"label", label},
                  {"node_name", node},
                  {"kind", kind},
                  {"source_scope", scope},
                  {"endpoint_url", endpoint},
                  {"key_fingerprint",
                   naim::ComputeKeyFingerprintHex(host->public_key_base64)},
                  {"updated_at", ControllerTimeSupport::UtcNowSqlTimestamp()}};
  profile["sealed_profile"] =
      naim::SealForSigningPublicKeyBase64(Json{{"id", id},
                                               {"kind", kind},
                                               {"source_scope", scope},
                                               {"endpoint_url", endpoint},
                                               {"credentials", secret}}
                                              .dump(),
                                          host->public_key_base64);
  auto values = Profiles(store);
  const auto found =
      std::find_if(values.begin(), values.end(),
                   [&](const auto &item) { return item.at("id") == id; });
  if (found == values.end()) {
    if (values.size() >= 100)
      throw std::invalid_argument("The Training credential registry is full.");
    values.push_back(profile);
  } else
    *found = profile;
  store.UpsertControllerSetting(setting, values.dump());
  return PublicProfile(profile);
}

nlohmann::json ResolveTrainingCredential(ControllerStore &store,
                                         const std::string &node,
                                         const Json &operation,
                                         const Json &parameters) {
  const auto id = parameters.value("credential_profile", std::string{});
  if (id.empty())
    return nullptr;
  if (operation.value("source_credentials", std::string{}) !=
      "node-sealed-file-v1")
    throw std::invalid_argument(
        "Update this executor to support sealed Training source credentials.");
  if (operation.value("category", std::string{}) != "source")
    throw std::invalid_argument(
        "Credentials can only be attached to source acquisition actions.");
  for (const auto &profile : Profiles(store)) {
    if (profile.at("id") != id)
      continue;
    if (profile.at("node_name") != node ||
        profile.at("kind") != parameters.at("source_type"))
      throw std::invalid_argument(
          "Choose a credential for this source type and node.");
    const auto source = parameters.at("source").get<std::string>();
    const auto scope = profile.at("source_scope").get<std::string>();
    if (source != scope && !(scope.ends_with('/') && source.starts_with(scope)))
      throw std::invalid_argument(
          "This source is outside the selected credential scope.");
    for (const auto &part : std::filesystem::path(source))
      if (part == "..")
        throw std::invalid_argument(
            "Use a source without parent path segments.");
    if (!parameters.value("endpoint_url", std::string{}).empty() &&
        parameters.at("endpoint_url") != profile.at("endpoint_url"))
      throw std::invalid_argument(
          "Use the endpoint configured in this credential profile.");
    const auto host = store.LoadRegisteredHost(node);
    if (!host || profile.at("key_fingerprint") !=
                     naim::ComputeKeyFingerprintHex(host->public_key_base64))
      throw std::invalid_argument(
          "Update this credential after the node signing key changes.");
    const auto capabilities = Json::parse(host->capabilities_json);
    if (capabilities.value("runtime_capabilities", Json::object())
            .value("training_credentials", 0) < 1)
      throw std::invalid_argument(
          "Update this node's worker to support Training credentials.");
    return profile.at("sealed_profile");
  }
  throw std::invalid_argument(
      "Choose an available Training credential profile.");
}

std::optional<HttpResponse>
TrainingService::HandleCredentials(const std::string &db_path,
                                   const HttpRequest &request) const {
  const std::string prefix = "/api/v1/training/credentials";
  if (request.path != prefix && !request.path.starts_with(prefix + "/"))
    return std::nullopt;
  try {
    ControllerStore store(db_path);
    if (request.path == prefix && request.method == "GET") {
      if (!TrainingOwnership(store, request).CanChangeTraining())
        return BuildJson(403, {{"message", "Sign in as a Training operator to "
                                           "list source credentials."}});
      return BuildJson(200, {{"profiles", TrainingCredentialProfiles(store)}});
    }
    if (request.path.starts_with(prefix + "/") && request.method == "PUT") {
      const auto input = naim::controller::HttpMessageSupport::ParseJsonBody(request);
      if (input.at("id").get<std::string>() !=
          request.path.substr(prefix.size() + 1))
        throw std::invalid_argument("The profile ID must match its address.");
      return BuildJson(
          200, {{"profile", SaveTrainingCredentialProfile(store, input)}});
    }
    return BuildJson(
        405,
        {{"message", "Use GET to list credentials or PUT to save a profile."}});
  } catch (const std::exception &error) {
    return BuildJson(422, {{"message", error.what()}});
  }
}
} // namespace naim::controller
