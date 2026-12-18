#pragma once

namespace naim::hostd {

// The phases of the host state restore (HostdHostStateRestoreSupport).
enum class HostStateRestorePhase {
  // Before Docker starts at boot: no controller and no containers yet.
  Storage,
  // When hostd starts: also reports each disk to the controller.
  Start,
  // Periodic check of a running hostd: reports only the disks it changed.
  Check,
};

}  // namespace naim::hostd
