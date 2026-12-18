#include "naim/host/app/hostd_model_device_admission.h"

#include <algorithm>
#include <regex>
#include <stdexcept>

#include "naim/platform/posix_file_descriptor.h"

#if defined(__linux__)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace naim::hostd {

void HostdModelDeviceAdmission::AdmitDevice(
    const std::filesystem::path& path, unsigned int model_uid,
    std::vector<unsigned int>& groups) const {
#if defined(__linux__)
  // Every containing directory is root controlled. A model cannot exchange a
  // pathname between inspection and Compose use. The descriptor pins the node
  // only during inspection; continued path stability trusts the host operator.
  std::filesystem::path directory = "/";
  for (const auto& component : path.parent_path().relative_path()) {
    directory /= component;
    struct stat state{};
    if (::lstat(directory.c_str(), &state) != 0 || !S_ISDIR(state.st_mode) ||
        state.st_uid != 0 || (state.st_mode & 0022) != 0) {
      throw std::runtime_error("GPU device directory is not operator controlled");
    }
  }
  struct stat state{};
  bool inspected = false;
  {
    platform::PosixFileDescriptor fd(::open(path.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
    if (fd.Get() < 0)
      throw std::runtime_error("Selected GPU device is unavailable: " + path.string());
    inspected = ::fstat(fd.Get(), &state) == 0;
  }
  if (!inspected || !S_ISCHR(state.st_mode) || state.st_uid != 0) {
    throw std::runtime_error("Selected GPU device is not a root-owned device node");
  }
  if ((state.st_mode & 0006) == 0006 ||
      (state.st_gid == model_uid && (state.st_mode & 0060) == 0060)) return;
  if ((state.st_mode & 0060) != 0060 || state.st_gid == 0 ||
      state.st_gid == 10002 || state.st_gid == 10003 || state.st_gid == 10004) {
    throw std::runtime_error("Selected GPU device needs a separate operator hardware group");
  }
  const auto group = static_cast<unsigned int>(state.st_gid);
  if (std::find(groups.begin(), groups.end(), group) == groups.end()) groups.push_back(group);
#else
  (void)path;
  (void)model_uid;
  (void)groups;
  throw std::runtime_error("Private GPU device admission requires the Linux host runtime");
#endif
}

NodeComposePlan HostdModelDeviceAdmission::Admit(const NodeComposePlan& plan) const {
  auto admitted = plan;
  for (auto& service : admitted.services) {
    service.device_group_ids.clear();
    const bool voice_model = service.voice_maker_component == VoiceMakerComponent::Model;
    if (!voice_model && service.inference_component != InferenceComponent::Model &&
        service.inference_component != InferenceComponent::Worker) continue;
    const unsigned int uid = voice_model ? 10003 : 10004;
    const auto devices = service.gpu_devices.empty() && service.gpu_device
        ? std::vector<std::string>{*service.gpu_device} : service.gpu_devices;
    if (devices.empty()) continue;
    if (service.gpu_backend == "vulkan") {
      const std::regex render_node("/dev/dri/renderD[0-9]+");
      for (const auto& device : devices) {
        if (std::regex_match(device, render_node))
          AdmitDevice(device, uid, service.device_group_ids);
      }
    } else if (service.gpu_backend == "rocm") {
      AdmitDevice("/dev/kfd", uid, service.device_group_ids);
      // The existing ROCm renderer exposes /dev/dri. Admit the groups for the
      // same root-controlled character nodes; do not add caller-chosen groups.
      const std::filesystem::path directory("/dev/dri");
#if defined(__linux__)
      struct stat state{};
      if (::lstat(directory.c_str(), &state) != 0 || !S_ISDIR(state.st_mode) ||
          state.st_uid != 0 || (state.st_mode & 0022) != 0)
        throw std::runtime_error("GPU device directory is not operator controlled");
#endif
      const std::regex device_node("(card|renderD)[0-9]+");
      for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        if (std::regex_match(entry.path().filename().string(), device_node))
          AdmitDevice(entry.path(), uid, service.device_group_ids);
      }
    }
    std::sort(service.device_group_ids.begin(), service.device_group_ids.end());
  }
  return admitted;
}

}  // namespace naim::hostd
