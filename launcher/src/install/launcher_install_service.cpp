#include "naim/install/install/launcher_install_service.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <optional>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/core/platform_compat.h"
#include "naim/install/install/install_options_error.h"
#include "naim/install/install/node_security_files.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"

namespace naim::launcher {

namespace {

constexpr const char* kControllerService = "naim-node-controller.service";
constexpr const char* kHostdService = "naim-node-hostd.service";
constexpr const char* kConnectorService = "naim-server-connector.service";
constexpr const char* kRestoreService = "naim-node-host-restore.service";

bool IsIpv4Address(const std::string& candidate) {
  int octet_count = 0;
  std::string octet;
  std::istringstream input(candidate);
  while (std::getline(input, octet, '.')) {
    if (octet.empty() || octet.size() > 3) {
      return false;
    }
    for (const char ch : octet) {
      if (!std::isdigit(static_cast<unsigned char>(ch))) {
        return false;
      }
    }
    const int value = std::stoi(octet);
    if (value < 0 || value > 255) {
      return false;
    }
    ++octet_count;
  }
  return octet_count == 4;
}

bool IsPrivateIpv4Address(const std::string& candidate) {
  if (!IsIpv4Address(candidate)) {
    return false;
  }
  std::istringstream input(candidate);
  std::string octet_text;
  std::vector<int> octets;
  while (std::getline(input, octet_text, '.')) {
    octets.push_back(std::stoi(octet_text));
  }
  if (octets.size() != 4) {
    return false;
  }
  return octets[0] == 10 ||
         (octets[0] == 172 && octets[1] >= 16 && octets[1] <= 31) ||
         (octets[0] == 192 && octets[1] == 168);
}

std::string ControllerHostFromUrl(const std::string& url) {
	const auto scheme = url.find("://");
	const auto authority_start = scheme == std::string::npos ? 0 : scheme + 3;
	const auto authority_end = url.find('/', authority_start);
	std::string authority = url.substr(
		  authority_start,
		  authority_end == std::string::npos ? std::string::npos : authority_end - authority_start);
	if (authority.empty() || authority.front() == '[') {
		return "";
	}
	const auto colon = authority.find(':');
	if (colon != std::string::npos) {
		authority.resize(colon);
	}
	return IsIpv4Address(authority) ? authority : "";
}

}  // namespace

LauncherInstallService::LauncherInstallService(
    const InstallLayoutResolver& install_layout_resolver,
    const ProcessRunner& process_runner,
    const InstalledProgram program)
    : install_layout_resolver_(install_layout_resolver),
      process_runner_(process_runner),
      program_(program) {}

std::string LauncherInstallService::NaimCliCommand(
    const std::filesystem::path& binary_path,
    const std::string& command,
    const std::filesystem::path& config_path) const {
  return "ExecStart=" + binary_path.string() + " node " + command + " --config " +
         config_path.string() + "\n";
}

void LauncherInstallService::CheckAddresses(const std::string& list, const std::string& name) {
  // A quotation mark, "%" or a line end changes the service file.
  static const std::regex kAddresses(R"([A-Za-z0-9._:/\[\], -]*)");
  if (!std::regex_match(list, kAddresses)) {
    throw InstallOptionsError("Use addresses with a comma between them for " + name + ".");
  }
}

void LauncherInstallService::MakeFolders(const InstallLayout& layout) {
  std::filesystem::create_directories(layout.state_root);
  std::filesystem::create_directories(layout.log_root);
  std::filesystem::create_directories(layout.systemd_dir);
}

std::string LauncherInstallService::StatusCommand(
    const InstallLayout& layout, const std::string& service) const {
  return std::string(install_layout_resolver_.IsUserServiceLayout(layout) ? "systemctl --user"
                                                                          : "systemctl") +
         " status " + service;
}

InstallResult LauncherInstallService::InstallController(ControllerInstallOptions options) const {
  CheckAddresses(options.control.mcp_allowed_hosts, "--mcp-allowed-hosts");
  CheckAddresses(options.control.mcp_allowed_origins, "--mcp-allowed-origins");
  if (options.control.internal_listen_host.empty()) {
    options.control.internal_listen_host = DefaultInternalListenHost();
  }
  const auto& layout = options.target.layout;
  const bool skip_systemctl = options.target.skip_systemctl;
  const std::string address = "http://127.0.0.1:" + std::to_string(options.control.listen_port);

  const auto keys_root = layout.state_root / "keys";
  const auto controller_private_key = keys_root / "controller.key.b64";
  const auto controller_public_key = keys_root / "controller.pub.b64";
  const auto hostd_private_key = keys_root / "hostd.key.b64";
  const auto hostd_public_key = keys_root / "hostd.pub.b64";
  if (options.agent) {
    NodeSecurityFiles(process_runner_).Install(layout, !skip_systemctl);
  }
  MakeFolders(layout);
  EnsureKeypair(controller_private_key, controller_public_key);
  if (options.agent) {
    EnsureKeypair(hostd_private_key, hostd_public_key);
  }
  const std::string controller_fingerprint =
      ComputePublicKeyFingerprint(controller_public_key);
  std::optional<HostdInstallOptions> local_hostd_options;
  if (options.agent) {
    local_hostd_options = HostdInstallOptions{
        .target = options.target,
        .node_name = options.node_name,
        .agent = *options.agent,
        .connection = {.controller_url = address,
                       .controller_fingerprint = controller_fingerprint,
                       .controller_internal_host = options.control.internal_listen_host},
    };
    auto& trim_interval = local_hostd_options->agent.managed_disk_trim_interval_sec;
    trim_interval = trim_interval.value_or(86400);
  }

  std::optional<ConnectorInstallOptions> connector_options;
  if (options.connector) {
    connector_options = ConnectorInstallOptions{.target = options.target,
                                                .node_name = options.node_name,
                                                .connector = *options.connector};
  }

  {
    naim::ControllerStore store((layout.state_root / "controller.sqlite").string());
    store.Initialize();
    if (options.agent) {
      naim::RegisteredHostRecord host;
      host.node_name = options.node_name;
      host.advertised_address = address;
      host.public_key_base64 = Trim(ReadTextFile(hostd_public_key));
      host.controller_public_key_fingerprint = controller_fingerprint;
      host.transport_mode = "out";
      host.execution_mode = options.agent->execution_mode;
      host.registration_state = "registered";
      host.session_state = "disconnected";
      host.capabilities_json =
          nlohmann::json{{"storage_root", options.agent->storage_root}}.dump();
      host.status_message = "prepared by naim-node install controller";
      store.UpsertRegisteredHost(host);
    }
  }

  WriteTextFile(
      layout.config_path,
      RenderConfigToml(
          &options,
          local_hostd_options.has_value() ? &*local_hostd_options : nullptr,
          connector_options.has_value() ? &*connector_options : nullptr,

          controller_private_key,
          controller_public_key,
          hostd_private_key,
          hostd_public_key,
          controller_fingerprint));

  WriteTextFile(
      layout.systemd_dir / kControllerService,
      RenderControllerUnit(options, layout.config_path));
  if (local_hostd_options.has_value()) {
    WriteTextFile(
        layout.systemd_dir / kHostdService,
        RenderHostdUnit(*local_hostd_options, layout.config_path));
  }
  if (connector_options.has_value()) {
    WriteTextFile(
        layout.systemd_dir / kConnectorService,
        RenderConnectorUnit(*connector_options, layout.config_path));
  }

  MaybeRunSystemctl({}, {"daemon-reload"}, skip_systemctl);
  MaybeRunSystemctl({kControllerService}, {"enable", "restart"}, skip_systemctl);
  if (local_hostd_options.has_value()) {
    InstallHostStateRestoreUnit(*local_hostd_options, skip_systemctl);
    MaybeRunSystemctl({kHostdService}, {"enable", "restart"}, skip_systemctl);
  }
  if (connector_options.has_value()) {
    MaybeRunSystemctl({kConnectorService}, {"enable", "restart"}, skip_systemctl);
  }

  return {.service = kControllerService,
          .status_command = StatusCommand(layout, kControllerService),
          .node_name = options.node_name,
          .controller_url = address,
          .controller_internal_url = "http://" + options.control.internal_listen_host + ":" +
                                     std::to_string(options.control.listen_port)};
}

InstallResult LauncherInstallService::InstallHostd(HostdInstallOptions options) const {
  const auto& layout = options.target.layout;
  const bool skip_systemctl = options.target.skip_systemctl;
  auto& connection = options.connection;
  if (connection.controller_internal_host.empty()) {
    connection.controller_internal_host = ControllerHostFromUrl(connection.controller_url);
  }
  NodeSecurityFiles(process_runner_).Install(layout, !skip_systemctl);
  StoreOnboardingKey(layout, connection);

  const auto keys_root = layout.state_root / "keys";
  const auto controller_private_key = keys_root / "controller.key.b64";
  const auto controller_public_key = keys_root / "controller.pub.b64";
  const auto hostd_private_key = keys_root / "hostd.key.b64";
  const auto hostd_public_key = keys_root / "hostd.pub.b64";
  MakeFolders(layout);
  EnsureKeypair(hostd_private_key, hostd_public_key);
  const std::string controller_fingerprint =
      !connection.controller_fingerprint.empty()
          ? connection.controller_fingerprint
          : (std::filesystem::exists(controller_public_key)
                 ? ComputePublicKeyFingerprint(controller_public_key)
                 : "");
  WriteTextFile(
      layout.config_path,
      RenderConfigToml(
          nullptr,
          &options,
          nullptr,
          controller_private_key,
          controller_public_key,
          hostd_private_key,
          hostd_public_key,
          controller_fingerprint));
  WriteTextFile(layout.systemd_dir / kHostdService, RenderHostdUnit(options, layout.config_path));
  MaybeRunSystemctl({}, {"daemon-reload"}, skip_systemctl);
  InstallHostStateRestoreUnit(options, skip_systemctl);
  MaybeRunSystemctl({kHostdService}, {"enable", "restart"}, skip_systemctl);
  return {.service = kHostdService,
          .status_command = StatusCommand(layout, kHostdService),
          .node_name = options.node_name,
          .controller_url = connection.controller_url,
          .agent_public_key = hostd_public_key};
}

void LauncherInstallService::StoreOnboardingKey(
    const InstallLayout& layout, ControlNodeConnection& connection) const {
  if (connection.onboarding_key_file && !connection.onboarding_key.empty()) {
    throw InstallOptionsError(
        "use either --onboarding-key-file or legacy --onboarding-key, not both");
  }
  if (!connection.onboarding_key_file && connection.onboarding_key.empty()) {
    return;
  }
  const auto secret = connection.onboarding_key_file
                          ? Trim(ReadTextFile(*connection.onboarding_key_file))
                          : connection.onboarding_key;
  if (secret.empty()) {
    throw InstallOptionsError("hostd onboarding key must not be empty");
  }
  const auto managed_secret = layout.state_root / "secrets" / "hostd-onboarding.key";
  WriteTextFile(managed_secret, secret + "\n");
  std::filesystem::permissions(
      managed_secret,
      std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
      std::filesystem::perm_options::replace);
  connection.onboarding_key.clear();
  connection.onboarding_key_file = managed_secret;
}

InstallResult LauncherInstallService::InstallConnector(
    const ConnectorInstallOptions& options) const {
  const auto& layout = options.target.layout;
  const bool skip_systemctl = options.target.skip_systemctl;
  MakeFolders(layout);
  WriteTextFile(
      layout.config_path,
      RenderConfigToml(nullptr, nullptr, &options, {}, {}, {}, {}, ""));
  WriteTextFile(
      layout.systemd_dir / kConnectorService,
      RenderConnectorUnit(options, layout.config_path));
  MaybeRunSystemctl({}, {"daemon-reload"}, skip_systemctl);
  MaybeRunSystemctl({kConnectorService}, {"enable", "restart"}, skip_systemctl);
  return {.service = kConnectorService,
          .status_command = StatusCommand(layout, kConnectorService),
          .node_name = options.node_name};
}

std::vector<ServiceState> LauncherInstallService::ServiceStates(
    const std::string& role, const ServiceOptions& options) const {
  std::vector<ServiceState> states;
  for (const std::string& unit : ParseRoleTargets(role)) {
    states.push_back(
        {.unit = unit, .installed = std::filesystem::exists(options.systemd_dir / unit)});
  }
  return states;
}

std::string LauncherInstallService::ActiveState(const std::string& unit) const {
  return process_runner_.CommandExists("systemctl")
             ? Trim(process_runner_.CaptureShellOutput(SystemctlCommand() + " is-active " + unit))
             : "";
}

void LauncherInstallService::ShowServices(const std::string& role) const {
  MaybeRunSystemctl(ParseRoleTargets(role), {"status"}, false);
}

void LauncherInstallService::VerifyServices(
    const std::string& role, const ServiceOptions& options) const {
  const std::vector<std::string> units = ParseRoleTargets(role);
  for (const std::string& unit : units) {
    const auto unit_path = options.systemd_dir / unit;
    if (!std::filesystem::exists(unit_path)) {
      throw std::runtime_error("missing unit file '" + unit_path.string() + "'");
    }
  }
  if (!process_runner_.CommandExists("systemd-analyze")) {
    if (options.skip_systemctl) {
      return;
    }
    throw std::runtime_error("systemd-analyze is required for service verify");
  }
  std::string command = "systemd-analyze verify";
  for (const std::string& unit : units) {
    command += " " + ShellEscape((options.systemd_dir / unit).string());
  }
  if (process_runner_.RunShellCommand(command) != 0) {
    throw std::runtime_error("systemd-analyze verify failed");
  }
}

void LauncherInstallService::ControlServices(
    const std::string& action, const std::string& role, const ServiceOptions& options) const {
  const std::vector<std::string> units = ParseRoleTargets(role);
  if (action == "start") {
    MaybeRunSystemctl(units, {"daemon-reload", "start"}, options.skip_systemctl);
  } else if (action == "stop") {
    MaybeRunSystemctl(units, {"stop"}, options.skip_systemctl);
  } else if (action == "restart") {
    MaybeRunSystemctl(units, {"daemon-reload", "restart"}, options.skip_systemctl);
  } else if (action == "uninstall") {
    UninstallServices(units, options);
  } else if (action == "verify") {
    VerifyServices(role, options);
  } else {
    throw InstallOptionsError("unsupported service action '" + action + "'");
  }
}

void LauncherInstallService::UninstallServices(
    const std::vector<std::string>& units, const ServiceOptions& options) const {
  MaybeRunSystemctl(units, {"disable", "stop"}, options.skip_systemctl);
  for (const std::string& unit : units) {
    std::filesystem::remove(options.systemd_dir / unit);
  }
  const auto restore_unit = options.systemd_dir / kRestoreService;
  const bool has_agent = std::ranges::find(units, kHostdService) != units.end();
  if (has_agent && std::filesystem::exists(restore_unit)) {
    MaybeRunSystemctl({kRestoreService}, {"disable"}, options.skip_systemctl);
    std::filesystem::remove(restore_unit);
  }
  MaybeRunSystemctl({}, {"daemon-reload"}, options.skip_systemctl);
}

std::string LauncherInstallService::RenderConfigToml(
    const ControllerInstallOptions* controller,
    const HostdInstallOptions* hostd,
    const ConnectorInstallOptions* connector,

    const std::filesystem::path& controller_private_key,
    const std::filesystem::path& controller_public_key,
    const std::filesystem::path& hostd_private_key,
    const std::filesystem::path& hostd_public_key,
    const std::string& controller_fingerprint) const {
  std::ostringstream out;
  out << "# generated by naim-node\n";
  if (controller) {
    out << "[controller]\n";
    out << "listen_host = \"" << controller->control.listen_host << "\"\n";
    out << "listen_port = " << controller->control.listen_port << "\n";
    out << "internal_listen_host = \"" << controller->control.internal_listen_host << "\"\n";
    out << "db_path = \"" << (controller->target.layout.state_root / "controller.sqlite").string()
        << "\"\n";
    out << "artifacts_root = \"" << (controller->target.layout.state_root / "artifacts").string()
        << "\"\n";
    out << "local_hostd_enabled = " << (controller->agent ? "true" : "false") << "\n";
    out << "controller_private_key = \"" << controller_private_key.string() << "\"\n";
    out << "controller_public_key = \"" << controller_public_key.string() << "\"\n";
    out << "worker_image = \"naim/worker-runtime:dev\"\n";
    out << "infer_image = \"naim/infer-runtime:dev\"\n\n";
  }
  if (hostd) {
    out << "[hostd]\n";
    out << "node_name = \"" << hostd->node_name << "\"\n";
    if (hostd->agent.compute || hostd->agent.storage) {
      out << "roles = \"" << (hostd->agent.compute ? "compute" : "")
          << (hostd->agent.compute && hostd->agent.storage ? "," : "")
          << (hostd->agent.storage ? "storage" : "") << "\"\n";
    }
    out << "controller_url = \"" << hostd->connection.controller_url << "\"\n";
    if (hostd->connection.onboarding_key_file) {
      out << "onboarding_key_file = \""
          << hostd->connection.onboarding_key_file->string() << "\"\n";
    }
    out << "transport_mode = \"" << hostd->connection.transport_mode << "\"\n";
    out << "execution_mode = \"" << hostd->agent.execution_mode << "\"\n";
    out << "listen_address = \"" << hostd->connection.listen_address << "\"\n";
    out << "storage_root = \"" << hostd->agent.storage_root << "\"\n";
    out << "runtime_root = \"" << (hostd->target.layout.state_root / "runtime").string() << "\"\n";
    out << "state_root = \"" << (hostd->target.layout.state_root / "hostd-state").string() << "\"\n";
    out << "compose_mode = \"" << hostd->agent.compose_mode << "\"\n";
    out << "host_private_key = \"" << hostd_private_key.string() << "\"\n";
    out << "host_public_key = \"" << hostd_public_key.string() << "\"\n";
    out << "trusted_controller_fingerprint = \"" << controller_fingerprint << "\"\n\n";
    out << "inventory_scan_interval_sec = " << hostd->agent.inventory_scan_interval_sec << "\n";
    out << "managed_disk_trim_interval_sec = "
        << hostd->agent.managed_disk_trim_interval_sec.value_or(3600) << "\n\n";
  }
  if (connector) {
    out << "[connector]\n";
    out << "node_name = \"" << connector->node_name << "\"\n";
    out << "listen_host = \"" << connector->connector.listen_host << "\"\n";
    out << "listen_port = " << std::to_string(connector->connector.listen_port) << "\n";
    out << "state_root = \"" << (connector->target.layout.state_root / "connector-state").string() << "\"\n";
  }
  return out.str();
}


std::string LauncherInstallService::RenderControllerUnit(
    const ControllerInstallOptions& options,
    const std::filesystem::path& config_path) const {
  const bool user_service = install_layout_resolver_.IsUserServiceLayout(options.target.layout);
  std::ostringstream out;
  out << "[Unit]\n";
  out << "Description=Naim Node Controller\n";
  out << "After=network-online.target";
  if (!user_service) {
    out << " docker.service";
  }
  out << "\n";
  out << "Wants=network-online.target\n\n";
  out << "[Service]\n";
  out << "Type=simple\n";
  out << "WorkingDirectory=" << options.target.layout.state_root.string() << "\n";
  if (program_ == InstalledProgram::kNaimCli) {
    out << NaimCliCommand(options.target.binary_path, "run --role control", config_path);
  } else {
    out << "ExecStart=" << options.target.binary_path.string()
        << " run controller"
        << " --db " << (options.target.layout.state_root / "controller.sqlite").string()
        << " --artifacts-root " << (options.target.layout.state_root / "artifacts").string()
        << " --listen-host " << options.control.listen_host
        << " --listen-port " << options.control.listen_port
        << " --internal-listen-host " << options.control.internal_listen_host
        << " --runtime-root " << (options.target.layout.state_root / "runtime").string()
        << " --state-root " << (options.target.layout.state_root / "hostd-state").string()
        << " --node " << options.node_name << "\n";
  }
  out << "Restart=always\n";
  out << "RestartSec=2\n";
  out << "Environment=NAIM_CONFIG=" << config_path.string() << "\n";
  out << "Environment=NAIM_SERVICE_MODE=1\n";
  out << "Environment=NAIM_CONTROLLER_INTERNAL_HOST=" << options.control.internal_listen_host << "\n";
  out << "Environment=NAIM_CONTROLLER_INTERNAL_UPSTREAM=http://"
      << options.control.internal_listen_host << ":" << options.control.listen_port << "\n";
  if (!options.control.mcp_allowed_hosts.empty()) {
    out << "Environment=\"NAIM_MCP_ALLOWED_HOSTS=" << options.control.mcp_allowed_hosts << "\"\n";
  }
  if (!options.control.mcp_allowed_origins.empty()) {
    out << "Environment=\"NAIM_MCP_ALLOWED_ORIGINS=" << options.control.mcp_allowed_origins << "\"\n";
  }
  out << "\n[Install]\n";
  out << "WantedBy=" << (user_service ? "default.target" : "multi-user.target") << "\n";
  return out.str();
}

std::string LauncherInstallService::RenderHostdUnit(
    const HostdInstallOptions& options,
    const std::filesystem::path& config_path) const {
  const bool user_service = install_layout_resolver_.IsUserServiceLayout(options.target.layout);
  std::ostringstream out;
  out << "[Unit]\n";
  out << "Description=Naim Node Host Agent\n";
  out << "After=network-online.target";
  if (!user_service) {
    out << " docker.service";
  }
  out << "\n";
  out << "Wants=network-online.target\n\n";
  out << "[Service]\n";
  out << "Type=simple\n";
  out << "WorkingDirectory=" << options.target.layout.state_root.string() << "\n";
  if (program_ == InstalledProgram::kNaimCli) {
    out << NaimCliCommand(options.target.binary_path, "run", config_path);
  } else {
    out << "ExecStart=" << options.target.binary_path.string()
        << " run hostd"
        << " --node " << options.node_name
        << " --storage-root " << options.agent.storage_root
        << " --runtime-root " << (options.target.layout.state_root / "runtime").string()
        << " --state-root " << (options.target.layout.state_root / "hostd-state").string()
        << " --compose-mode " << options.agent.compose_mode;
    if (!options.connection.controller_url.empty()) {
      out << " --controller " << options.connection.controller_url;
      if (!options.connection.controller_fingerprint.empty()) {
        out << " --controller-fingerprint " << options.connection.controller_fingerprint;
      }
    } else {
      out << " --db " << (options.target.layout.state_root / "controller.sqlite").string();
    }
    out << "\n";
  }
  out << "Restart=always\n";
  out << "RestartSec=2\n";
  out << "Environment=NAIM_CONFIG=" << config_path.string() << "\n";
  out << "Environment=NAIM_SERVICE_MODE=1\n";
  if (!options.connection.controller_internal_host.empty()) {
    out << "Environment=NAIM_CONTROLLER_INTERNAL_HOST="
        << options.connection.controller_internal_host << "\n";
  }
  out << "\n";
  out << "[Install]\n";
  out << "WantedBy=" << (user_service ? "default.target" : "multi-user.target") << "\n";
  return out.str();
}

std::string LauncherInstallService::RenderHostStateRestoreUnit(
    const HostdInstallOptions& options,
    const std::filesystem::path& config_path) const {
  std::ostringstream out;
  out << "[Unit]\n";
  out << "Description=Naim Node Host State Restore\n";
  // After nftables.service: a ruleset load with "flush ruleset" removes the guards.
  out << "After=local-fs.target nftables.service\n";
  out << "Before=docker.service naim-node-hostd.service\n\n";
  out << "[Service]\n";
  out << "Type=oneshot\n";
  out << "RemainAfterExit=yes\n";
  out << "TimeoutStartSec=1800\n";
  if (program_ == InstalledProgram::kNaimCli) {
    out << NaimCliCommand(options.target.binary_path, "restore --phase storage", config_path);
  } else {
    out << "ExecStart=" << (options.target.binary_path.parent_path() / "naim-hostd").string()
        << " restore-host-state --phase storage"
        << " --node " << options.node_name
        << " --storage-root " << options.agent.storage_root
        << " --runtime-root " << (options.target.layout.state_root / "runtime").string()
        << " --state-root " << (options.target.layout.state_root / "hostd-state").string()
        << "\n";
  }
  out << "Environment=NAIM_CONFIG=" << config_path.string() << "\n\n";
  out << "[Install]\n";
  out << "WantedBy=multi-user.target\n";
  return out.str();
}

void LauncherInstallService::InstallHostStateRestoreUnit(
    const HostdInstallOptions& options,
    const bool skip_systemctl) const {
  if (install_layout_resolver_.IsUserServiceLayout(options.target.layout)) {
    return;
  }
  WriteTextFile(
      options.target.layout.systemd_dir / kRestoreService,
      RenderHostStateRestoreUnit(options, options.target.layout.config_path));
  MaybeRunSystemctl({}, {"daemon-reload"}, skip_systemctl);
  MaybeRunSystemctl({kRestoreService}, {"enable"}, skip_systemctl);
}

std::string LauncherInstallService::RenderConnectorUnit(const ConnectorInstallOptions &options,
                                                        const std::filesystem::path &config_path) const {
  const bool user_service = install_layout_resolver_.IsUserServiceLayout(options.target.layout);
  std::ostringstream out;
  out << "[Unit]\n";
  out << "Description=Naim Server Connector\n";
  out << "After=network-online.target";
  if (!user_service) {
    out << " docker.service";
  }
  out << "\n";
  out << "Wants=network-online.target\n\n";
  out << "[Service]\n";
  out << "Type=simple\n";
  out << "WorkingDirectory=" << options.target.layout.state_root.string() << "\n";
  if (program_ == InstalledProgram::kNaimCli) {
    out << NaimCliCommand(options.target.binary_path, "run --role connector", config_path);
  } else {
    out << "ExecStart=" << options.target.binary_path.string()
        << " run connector"
        << " --listen-host " << options.connector.listen_host
        << " --listen-port " << options.connector.listen_port
        << " --node " << (options.node_name.size() ? options.node_name: "naim-connector")
        << " --state-root " << (options.target.layout.state_root / "connector-state").string();
    out << "\n";
  }
  out << "Restart=always\n";
  out << "RestartSec=2\n";
  out << "Environment=NAIM_CONFIG=" << config_path.string() << "\n";
  out << "Environment=NAIM_SERVICE_MODE=1\n\n";
  out << "[Install]\n";
  out << "WantedBy=" << (user_service ? "default.target" : "multi-user.target") << "\n";
  return out.str();
}

std::string LauncherInstallService::DefaultInternalListenHost() const {
  const std::string route_probe = Trim(process_runner_.CaptureShellOutput(
      "sh -c \"ip -4 route get 1.1.1.1 2>/dev/null | sed -n 's/.* src \\([0-9.]*\\).*/\\1/p'\""));
  if (IsPrivateIpv4Address(route_probe)) {
    return route_probe;
  }

  const std::string host_ips = Trim(process_runner_.CaptureShellOutput("hostname -I 2>/dev/null"));
  if (!host_ips.empty()) {
    std::istringstream input(host_ips);
    std::string host_ip;
    while (input >> host_ip) {
      if (IsPrivateIpv4Address(host_ip)) {
        return host_ip;
      }
    }
    input.clear();
    input.str(host_ips);
    while (input >> host_ip) {
      if (IsIpv4Address(host_ip) && host_ip != "127.0.0.1") {
        return host_ip;
      }
    }
  }
  return "127.0.0.1";
}

std::vector<std::string> LauncherInstallService::ParseRoleTargets(
    const std::string& role) const {
  if (role == "controller") {
    return {kControllerService};
  }
  if (role == "hostd") {
    return {kHostdService};
  }
  if (role == "connector") {
    return {kConnectorService};
  }
  if (role == "controller-hostd") {
    return {kControllerService, kHostdService};
  }
  throw InstallOptionsError("unknown service role '" + role + "'");
}

std::string LauncherInstallService::SystemctlCommand() {
  return naim::platform::HasElevatedPrivileges() ? "systemctl" : "systemctl --user";
}

void LauncherInstallService::MaybeRunSystemctl(
    const std::vector<std::string>& units,
    const std::vector<std::string>& actions,
    const bool skip_systemctl) const {
  if (skip_systemctl) {
    return;
  }
  if (!process_runner_.CommandExists("systemctl")) {
    throw std::runtime_error("systemctl is required for service lifecycle commands");
  }
  for (const std::string& action : actions) {
    std::string command = SystemctlCommand() + " " + action;
    if (action != "daemon-reload") {
      for (const std::string& unit : units) {
        command += " " + unit;
      }
    }
    if (process_runner_.RunShellCommand(command) != 0) {
      throw std::runtime_error("systemctl " + action + " failed");
    }
  }
}

void LauncherInstallService::EnsureKeypair(
    const std::filesystem::path& private_key_path,
    const std::filesystem::path& public_key_path) const {
  if (std::filesystem::exists(private_key_path) &&
      std::filesystem::exists(public_key_path)) {
    return;
  }
  std::filesystem::create_directories(private_key_path.parent_path());
  const auto keypair = naim::GenerateSigningKeypair();
  WriteTextFile(private_key_path, keypair.private_key_base64 + "\n");
  WriteTextFile(public_key_path, keypair.public_key_base64 + "\n");
  std::filesystem::permissions(
      private_key_path,
      std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
      std::filesystem::perm_options::replace);
}

std::string LauncherInstallService::ComputePublicKeyFingerprint(
    const std::filesystem::path& public_key_path) const {
  return naim::ComputeKeyFingerprintHex(Trim(ReadTextFile(public_key_path)));
}

std::string LauncherInstallService::ReadTextFile(
    const std::filesystem::path& path) const {
  std::ifstream input(path);
  if (!input) {
    throw std::runtime_error("failed to read file '" + path.string() + "'");
  }
  std::ostringstream buffer;
  buffer << input.rdbuf();
  return buffer.str();
}

void LauncherInstallService::WriteTextFile(
    const std::filesystem::path& path,
    const std::string& content) const {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream output(path);
  if (!output) {
    throw std::runtime_error("failed to write file '" + path.string() + "'");
  }
  output << content;
}

std::string LauncherInstallService::Trim(const std::string& value) const {
  std::size_t begin = 0;
  while (begin < value.size() &&
         std::isspace(static_cast<unsigned char>(value[begin])) != 0) {
    ++begin;
  }
  std::size_t end = value.size();
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(value[end - 1])) != 0) {
    --end;
  }
  return value.substr(begin, end - begin);
}

std::string LauncherInstallService::ShellEscape(const std::string& value) const {
  std::string escaped = "'";
  for (const char ch : value) {
    if (ch == '\'') {
      escaped += "'\"'\"'";
    } else {
      escaped += ch;
    }
  }
  escaped += "'";
  return escaped;
}

}  // namespace naim::launcher
