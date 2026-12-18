#pragma once

#include <optional>
#include <string>

namespace naim::controller {

class IReadModelCliService {
 public:
  virtual ~IReadModelCliService() = default;

  virtual int ShowHostAssignments(
      const std::string& db_path,
      const std::optional<std::string>& node_name) const = 0;
  virtual int ShowHostObservations(
      const std::string& db_path,
      const std::optional<std::string>& plane_name,
      const std::optional<std::string>& node_name,
      int stale_after_seconds) const = 0;
  virtual int ShowNodeAvailability(
      const std::string& db_path,
      const std::optional<std::string>& node_name) const = 0;
  virtual int ShowHostHealth(
      const std::string& db_path,
      const std::optional<std::string>& node_name,
      int stale_after_seconds) const = 0;
  virtual int ShowTelemetryHealth(
      const std::string& db_path,
      const std::optional<std::string>& plane_name) const = 0;
  virtual int ShowEvents(
      const std::string& db_path,
      const std::optional<std::string>& plane_name,
      const std::optional<std::string>& node_name,
      const std::optional<std::string>& worker_name,
      const std::optional<std::string>& category,
      int limit) const = 0;
  virtual int ShowState(const std::string& db_path) const = 0;
  virtual int ShowDiskState(
      const std::string& db_path,
      const std::optional<std::string>& node_name,
      const std::optional<std::string>& plane_name) const = 0;
};

}  // namespace naim::controller
