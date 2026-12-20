#pragma once

namespace naim::launcher {

// The state of the files for the isolation of containers after an installation.
enum class NodeSecurityState {
  // The files are in place and the kernel has the AppArmor profiles.
  kLoaded,
  // The files are in place. AppArmor is off, so the kernel needs no profiles.
  kAppArmorOff,
  // The files are in place, but the kernel did not get the profiles.
  kNotLoaded,
  // A user service cannot write the files.
  kNoFiles,
};

}  // namespace naim::launcher
