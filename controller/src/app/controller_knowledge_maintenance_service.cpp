#include "naim/controller/app/controller_knowledge_maintenance_service.h"

#include <cerrno>
#include <iostream>
#include <stdexcept>
#include <utility>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <sys/locking.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace naim::controller {

ControllerKnowledgeMaintenanceService::ControllerKnowledgeMaintenanceService(
    std::filesystem::path controller_db_path,
    MaintenanceTask recalculate_usage_indexes,
    MaintenanceTask clean_unused_data,
    Schedule schedule)
    : lock_path_(controller_db_path.string() + ".knowledge-maintenance.lock"),
      recalculate_usage_indexes_(std::move(recalculate_usage_indexes)),
      clean_unused_data_(std::move(clean_unused_data)),
      schedule_(schedule) {
  if (!recalculate_usage_indexes_ || !clean_unused_data_) {
    throw std::invalid_argument("knowledge maintenance tasks are required");
  }
  if (schedule_.recalculation_interval <= std::chrono::milliseconds::zero() ||
      schedule_.cleanup_delay <= std::chrono::milliseconds::zero()) {
    throw std::invalid_argument("knowledge maintenance intervals must be positive");
  }
}

ControllerKnowledgeMaintenanceService::~ControllerKnowledgeMaintenanceService() {
  Stop();
}

bool ControllerKnowledgeMaintenanceService::Start() {
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  if (worker_.joinable()) {
    return lock_fd_ >= 0;
  }
  if (!TryAcquireLease()) {
    return false;
  }
  stop_requested_.store(false);
  try {
    worker_ = std::thread([this]() { Run(); });
  } catch (...) {
    ReleaseLease();
    throw;
  }
  return true;
}

void ControllerKnowledgeMaintenanceService::Stop() {
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  stop_requested_.store(true);
  wait_cv_.notify_all();
  if (worker_.joinable()) {
    worker_.join();
  }
  ReleaseLease();
}

bool ControllerKnowledgeMaintenanceService::owns_lease() const {
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  return lock_fd_ >= 0;
}

bool ControllerKnowledgeMaintenanceService::TryAcquireLease() {
  std::filesystem::create_directories(lock_path_.parent_path());
#if defined(_WIN32)
  const int fd = _open(
      lock_path_.string().c_str(),
      _O_RDWR | _O_CREAT | _O_BINARY,
      _S_IREAD | _S_IWRITE);
  if (fd < 0) {
    throw std::runtime_error(
        "failed to open controller knowledge maintenance lock: " + lock_path_.string());
  }
  if (_lseek(fd, 0, SEEK_SET) < 0 || _locking(fd, _LK_NBLCK, 1) != 0) {
    const int lock_error = errno;
    _close(fd);
    if (lock_error == EACCES || lock_error == EDEADLK) {
      return false;
    }
    throw std::runtime_error(
        "failed to acquire controller knowledge maintenance lock: " + lock_path_.string());
  }
#else
  const int fd = ::open(lock_path_.c_str(), O_RDWR | O_CREAT, 0644);
  if (fd < 0) {
    throw std::runtime_error(
        "failed to open controller knowledge maintenance lock: " + lock_path_.string());
  }
  if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
    const int lock_error = errno;
    ::close(fd);
    if (lock_error == EWOULDBLOCK || lock_error == EAGAIN) {
      return false;
    }
    throw std::runtime_error(
        "failed to acquire controller knowledge maintenance lock: " + lock_path_.string());
  }
#endif
  lock_fd_ = fd;
  return true;
}

void ControllerKnowledgeMaintenanceService::ReleaseLease() {
  if (lock_fd_ < 0) {
    return;
  }
#if defined(_WIN32)
  _lseek(lock_fd_, 0, SEEK_SET);
  _locking(lock_fd_, _LK_UNLCK, 1);
  _close(lock_fd_);
#else
  ::flock(lock_fd_, LOCK_UN);
  ::close(lock_fd_);
#endif
  lock_fd_ = -1;
}

bool ControllerKnowledgeMaintenanceService::WaitFor(
    const std::chrono::milliseconds duration) {
  std::unique_lock<std::mutex> lock(wait_mutex_);
  return !wait_cv_.wait_for(
      lock, duration, [this]() { return stop_requested_.load(); });
}

void ControllerKnowledgeMaintenanceService::Run() {
  while (WaitFor(schedule_.recalculation_interval)) {
    try {
      recalculate_usage_indexes_();
      if (!WaitFor(schedule_.cleanup_delay)) {
        return;
      }
      clean_unused_data_();
    } catch (const std::exception& error) {
      std::cerr << "controller knowledge maintenance failed: " << error.what() << '\n';
    }
  }
}

}  // namespace naim::controller
