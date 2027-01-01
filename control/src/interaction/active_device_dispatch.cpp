#include "naim/control/interaction/active_device_dispatch.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <map>
#include <mutex>
#include <set>

#include "naim/runtime/dispatch_reservation_contract.h"
#include "naim/runtime/scheduling_telemetry.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_statement.h"
#include "naim/state/store_transaction.h"

namespace naim::controller {
namespace {

std::string RandomIdentity() {
  const auto token = RandomTokenBase64(32);
  if (token.empty()) throw InteractionDispatchError("dispatch_storage_unavailable", 503);
  return ComputeSha256Hex(token);
}

const std::string& Owner() {
  static const std::string owner = RandomIdentity();
  return owner;
}

std::string LeaseId(const std::string& capability) {
  return ComputeSha256Hex(capability);
}

using Connection = std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)>;
std::mutex retained_mutex;
struct Quarantine {
  std::string path;
  std::vector<std::string> devices;
  bool requires_reconciliation;
};
std::map<std::string, Quarantine> retained_devices;

Connection Open(const std::string& path) {
  sqlite3* db = nullptr;
  const int status = sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr);
  Connection connection(db, sqlite3_close_v2);
  if (status != SQLITE_OK || sqlite3_busy_timeout(db, 100) != SQLITE_OK)
    throw InteractionDispatchError("dispatch_storage_unavailable", 503);
  return connection;
}

bool Persistent(const std::string& path) {
  return !path.empty() && path != ":memory:";
}

struct BlockedDevice {
  std::string device;
  bool requires_reconciliation;
};

std::vector<BlockedDevice> Blocked(sqlite3* db, const std::string& path) {
  SqliteStatement rows(db,
      "SELECT DISTINCT device, completion_proof='' FROM dispatch_active_devices_v1 "
      "WHERE owner<>? OR uncertain=1");
  rows.BindText(1, Owner());
  std::vector<BlockedDevice> blocked;
  while (rows.StepRow()) {
    blocked.push_back({reinterpret_cast<const char*>(sqlite3_column_text(rows.raw(), 0)),
                       sqlite3_column_int(rows.raw(), 1) != 0});
  }
  std::lock_guard lock(retained_mutex);
  for (const auto& [id, quarantine] : retained_devices) {
    if (quarantine.path != path) continue;
    for (const auto& device : quarantine.devices)
      blocked.push_back({device, quarantine.requires_reconciliation});
  }
  return blocked;
}

bool BlocksPlacement(const std::string& device, const std::vector<std::string>& placement) {
  return device == "*" || std::ranges::find(placement, "*") != placement.end() ||
         std::ranges::find(placement, device) != placement.end();
}

bool Insert(sqlite3* db, const std::string& path, const std::string& id,
            const std::string& plane, int generation,
            const std::string& executor, std::vector<std::string> devices,
            const std::string& completion_proof = {}) {
  if (devices.empty()) devices.emplace_back("*");
  const auto blocked = Blocked(db, path);
  if (std::ranges::any_of(blocked, [&](const auto& device) {
        return BlocksPlacement(device.device, devices);
      })) return false;

  for (const auto& device : devices) {
    SqliteStatement row(db,
        "INSERT INTO dispatch_active_devices_v1 "
        "(lease_id,owner,device,plane,generation,executor,completion_proof) VALUES (?,?,?,?,?,?,?)");
    row.BindText(1, id);
    row.BindText(2, Owner());
    row.BindText(3, device);
    row.BindText(4, plane);
    row.BindInt(5, generation);
    row.BindText(6, executor);
    row.BindText(7, completion_proof);
    row.StepDone();
  }
  return true;
}

bool Delete(sqlite3* db, const std::string& id, const std::string& plane,
            const std::string& executor, const std::string& completion_proof = {}) {
  SqliteStatement row(db,
      "DELETE FROM dispatch_active_devices_v1 WHERE lease_id=? AND plane=? "
      "AND (?='' OR executor=?) AND (?='' OR completion_proof=?)");
  row.BindText(1, id);
  row.BindText(2, plane);
  row.BindText(3, executor);
  row.BindText(4, executor);
  row.BindText(5, completion_proof);
  row.BindText(6, completion_proof);
  row.StepDone();
  return sqlite3_changes(db) > 0;
}

}  // namespace

ActiveDeviceDispatch::ActiveDeviceDispatch(
    std::string path, std::string plane, int generation, std::string executor,
    std::shared_ptr<InteractionDispatchQueue::Permit> permit, const std::string& capability,
    std::vector<std::string> fallback_devices)
    : path_(std::move(path)), plane_(std::move(plane)), executor_(std::move(executor)),
      generation_(generation), permit_(std::move(permit)),
      fallback_devices_(std::move(fallback_devices)),
      id_(IsDispatchReservation(capability) ? LeaseId(capability) : RandomIdentity()),
      exact_(IsDispatchReservation(capability)) {}

ActiveDeviceDispatch::~ActiveDeviceDispatch() {
  if (!pending_) {
    if (permit_) permit_->Release();
    return;
  }
  bool incomplete = false;
  try {
    const auto connection = Open(path_);
    StoreTransaction transaction(connection.get());
    SqliteStatement row(connection.get(),
        "UPDATE dispatch_active_devices_v1 SET uncertain=1 WHERE lease_id=? AND plane=?");
    row.BindText(1, id_);
    row.BindText(2, plane_);
    row.StepDone();
    const bool found = sqlite3_changes(connection.get()) > 0;
    transaction.Commit();
    incomplete = found;
  } catch (const std::exception&) {
    auto devices = permit_ ? permit_->Devices() : fallback_devices_;
    if (devices.empty()) devices.emplace_back("*");
    std::lock_guard lock(retained_mutex);
    retained_devices.emplace(id_, Quarantine{path_, std::move(devices), !exact_});
    std::clog << "[naim-dispatch] could not mark device reservation outcome unknown\n";
  }
  if (permit_) {
    if (incomplete) permit_->RecordIncomplete();
    permit_->Release();
  }
}

void ActiveDeviceDispatch::Start() {
  if ((!permit_ && fallback_devices_.empty()) || !Persistent(path_)) return;
  if (!exact_) {
    const auto connection = Open(path_);
    StoreTransaction transaction(connection.get());
    const char* mode = std::getenv("NAIM_ADAPTIVE_DISPATCH");
    const bool require_applied = mode && std::string_view(mode) == "enforce";
    if (generation_ > 0) {
      SqliteStatement current(connection.get(),
          "SELECT 1 FROM planes WHERE name=? AND state='running' AND generation=? "
          "AND (?=0 OR applied_generation=?)");
      current.BindText(1, plane_);
      current.BindInt(2, generation_);
      current.BindInt(3, require_applied);
      current.BindInt(4, generation_);
      if (!current.StepRow()) throw InteractionDispatchError("dispatch_plane_changed", 409);
    }
    if (!Insert(connection.get(), path_, id_, plane_, generation_, executor_,
                permit_ ? permit_->Devices() : fallback_devices_))
      throw InteractionDispatchError("dispatch_device_outcome_pending", 503);
    transaction.Commit();
  }
  pending_ = true;
}

void ActiveDeviceDispatch::Complete() noexcept {
  if (!pending_) return;
  try {
    const auto connection = Open(path_);
    Delete(connection.get(), id_, plane_, exact_ ? "" : executor_);
    pending_ = false;
  } catch (const std::exception&) {
    std::clog << "[naim-dispatch] could not release completed device reservation\n";
  }
}

std::vector<std::string> ActiveDeviceDispatch::BlockedDevices(const std::string& path) {
  if (!Persistent(path)) return {};
  std::set<std::string> devices;
  for (const auto& entry : Blocked(Open(path).get(), path)) devices.insert(entry.device);
  return {devices.begin(), devices.end()};
}

InteractionDispatchQueue::AdmissionCheck ActiveDeviceDispatch::WaitForDevices(
    const std::string& path, std::vector<std::vector<std::string>> placements,
    const std::string& lane, const std::string& request_id) {
  if (!Persistent(path) || placements.empty()) return {};
  for (auto& placement : placements) {
    if (placement.empty()) placement.emplace_back("*");
  }
  auto probe = [path, choices = placements, lane, request_id, waiting = false]() mutable {
    const auto blocked = Blocked(Open(path).get(), path);
    const auto all_placements_blocked = [&](bool direct_only) {
      return std::ranges::all_of(choices, [&](const auto& placement) {
        return std::ranges::any_of(blocked, [&](const auto& entry) {
          return (!direct_only || entry.requires_reconciliation) &&
                 BlocksPlacement(entry.device, placement);
        });
      });
    };
    if (all_placements_blocked(true))
      throw InteractionDispatchError("dispatch_device_outcome_pending", 503);
    if (!waiting && !request_id.empty() && all_placements_blocked(false)) {
      waiting = true;
      LogSchedulingEvent({{"event", "admission"}, {"outcome", "waiting"},
                          {"reason", "dispatch_finish_pending"}, {"lane", lane},
                          {"request_id", request_id}});
    }
    std::set<std::string> devices;
    for (const auto& entry : blocked) devices.insert(entry.device);
    return std::vector<std::string>{devices.begin(), devices.end()};
  };
  return {std::move(placements), std::move(probe)};
}

bool ActiveDeviceDispatch::Claim(
    const std::string& path, const std::string& plane, int generation,
    const std::string& replica, const std::string& capability,
    const std::string& nonce, const std::string& digest,
    const std::vector<std::string>& devices, const std::function<bool()>& check_permit) {
  const auto connection = Open(path);
  StoreTransaction transaction(connection.get());
  const auto id = LeaseId(capability);
  const auto proof = ComputeSha256Hex(nonce + ":" + digest);
  SqliteStatement finished(connection.get(),
      "SELECT 1 FROM dispatch_finished_v1 WHERE lease_id=? AND plane=? "
      "AND executor=? AND completion_proof=?");
  finished.BindText(1, id);
  finished.BindText(2, plane);
  finished.BindText(3, replica);
  finished.BindText(4, proof);
  if (finished.StepRow()) return false;
  SqliteStatement current(connection.get(),
      "SELECT 1 FROM planes WHERE name=? AND state='running' AND generation=? AND applied_generation=?");
  current.BindText(1, plane);
  current.BindInt(2, generation);
  current.BindInt(3, generation);
  if (!current.StepRow() || !check_permit() ||
      !Insert(connection.get(), path, id, plane, generation, replica, devices, proof))
    return false;
  transaction.Commit();
  return true;
}

void ActiveDeviceDispatch::Finish(const std::string& path, const std::string& plane,
                                   const std::string& replica, const std::string& capability,
                                   const std::string& nonce, const std::string& digest) {
  const auto id = LeaseId(capability);
  const auto proof = ComputeSha256Hex(nonce + ":" + digest);
  const auto connection = Open(path);
  StoreTransaction transaction(connection.get());
  // A timed-out claim can arrive after this finish. Retain the terminal
  // receipt longer than the maximum lifetime of a preparatory reservation.
  SqliteStatement(connection.get(),
      "DELETE FROM dispatch_finished_v1 WHERE expires_at<=unixepoch()").StepDone();
  SqliteStatement finished(connection.get(),
      "INSERT INTO dispatch_finished_v1 VALUES (?,?,?,?,unixepoch()+600) "
      "ON CONFLICT DO NOTHING");
  finished.BindText(1, id);
  finished.BindText(2, plane);
  finished.BindText(3, replica);
  finished.BindText(4, proof);
  finished.StepDone();
  const bool removed = Delete(connection.get(), id, plane, replica, proof);
  transaction.Commit();
  std::lock_guard lock(retained_mutex);
  if (removed) retained_devices.erase(id);
}

}  // namespace naim::controller
