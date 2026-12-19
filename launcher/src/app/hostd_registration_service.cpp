#include "naim/install/app/hostd_registration_service.h"

#include <cctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>

#include <nlohmann/json.hpp>

#include "naim/state/sqlite_store.h"

namespace naim::launcher {

namespace fs = std::filesystem;

void HostdRegistrationService::Connect(const HostdRegistrationOptions& options) const {
  naim::ControllerStore store(options.db_path);
  store.Initialize();
  naim::RegisteredHostRecord record;
  record.node_name = options.node_name;
  record.advertised_address = options.advertised_address;
  record.public_key_base64 = ReadPublicKeyBase64Argument(options.public_key);
  record.controller_public_key_fingerprint = options.controller_fingerprint;
  record.transport_mode = options.transport_mode;
  record.execution_mode = options.execution_mode;
  record.registration_state = "registered";
  record.session_state = "disconnected";
  record.capabilities_json = "{}";
  record.status_message = "registered by " + options.source;
  store.UpsertRegisteredHost(record);
  store.AppendEvent(naim::EventRecord{
      0,
      "",
      options.node_name,
      "",
      std::nullopt,
      std::nullopt,
      "host-registry",
      "registered",
      "info",
      "registered hostd node",
      nlohmann::json{{"source", options.source}}.dump(),
      "",
  });
  std::cout << "registered hostd node=" << options.node_name << "\n";
}

std::string HostdRegistrationService::ReadPublicKeyBase64Argument(const std::string& value) const {
  const fs::path candidate(value);
  if (fs::exists(candidate)) {
    return Trim(ReadTextFile(candidate));
  }
  return value;
}

std::string HostdRegistrationService::ReadTextFile(const fs::path& path) const {
  std::ifstream input(path);
  if (!input) {
    throw std::runtime_error("failed to read file '" + path.string() + "'");
  }
  std::ostringstream buffer;
  buffer << input.rdbuf();
  return buffer.str();
}

std::string HostdRegistrationService::Trim(const std::string& value) const {
  std::size_t begin = 0;
  while (begin < value.size() && std::isspace(static_cast<unsigned char>(value[begin])) != 0) {
    ++begin;
  }
  std::size_t end = value.size();
  while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1])) != 0) {
    --end;
  }
  return value.substr(begin, end - begin);
}

}  // namespace naim::launcher
