#pragma once

#include <cstdint>
#include <string>

#include "naim/api/settings/control_node_settings.h"
#include "naim/settings/environment.h"

namespace naim::controller {

// Reads the settings of a control node from the NAIM_* variables. Only a program
// calls it. A variable that is not set or is empty has the default of the settings.
class ControlNodeSettingsLoader final {
 public:
  explicit ControlNodeSettingsLoader(const Environment& environment);

  // All settings without control.telemetry.
  ControlNodeSettings Load() const;
  // Throws std::invalid_argument for a wrong number. So only a program that uses
  // the telemetry reads these variables.
  TelemetrySettings Telemetry() const;
  PublicLinks Links() const;

 private:
  SignInSettings SignIn() const;
  ModelToolSettings ModelTools() const;
  RetentionSettings Retention() const;
  SkillSettings Skills() const;
  // Replaces the value of `setting` when the variable has one.
  template <typename Number>
  void ReadNumber(const char* name, Number& setting) const;

  const Environment& environment_;
};

}  // namespace naim::controller
