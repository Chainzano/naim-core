#pragma once

#include <string>

#include "naim/control/infra/controller_print_service.h"
#include "naim/control/infra/controller_time_support.h"

namespace naim::controller {

class PlaneStatePresentationSupport {
 public:
  virtual ~PlaneStatePresentationSupport() = default;

  virtual std::string FormatTimestamp(const std::string& value) const = 0;
  virtual void PrintStateSummary(std::ostream& out, const naim::DesiredState& state) const = 0;
};

class ControllerPlaneStatePresentationSupport final
    : public PlaneStatePresentationSupport {
 public:
  explicit ControllerPlaneStatePresentationSupport(
      const ControllerPrintService& controller_print_service);

  std::string FormatTimestamp(const std::string& value) const override;
  void PrintStateSummary(std::ostream& out, const naim::DesiredState& state) const override;

 private:
  const ControllerPrintService& controller_print_service_;
};

}  // namespace naim::controller
