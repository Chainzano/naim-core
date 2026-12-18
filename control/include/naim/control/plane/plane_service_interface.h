#pragma once

#include <string>

namespace naim::controller {

class IPlaneService {
 public:
  virtual ~IPlaneService() = default;

  virtual int ListPlanes() const = 0;
  virtual int ShowPlane(const std::string& plane_name) const = 0;
  virtual int StartPlane(const std::string& plane_name) const = 0;
  virtual int StopPlane(const std::string& plane_name) const = 0;
  virtual int DeletePlane(const std::string& plane_name) const = 0;
};

}  // namespace naim::controller
