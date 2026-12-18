#include "naim/controller/app/controller_knowledge_maintenance_service.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

namespace {

using namespace std::chrono_literals;
using naim::controller::ControllerKnowledgeMaintenanceService;

void Expect(const bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void TestSingleMaintenanceOwnerAndPromptShutdown() {
  const auto root = std::filesystem::temp_directory_path() /
                    ("naim-controller-maintenance-tests-" +
                     std::to_string(
                         std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(root);
  const auto database_path = root / "controller.sqlite";
  std::atomic<int> recalculation_count{0};
  std::atomic<int> cleanup_count{0};
  const ControllerKnowledgeMaintenanceService::Schedule short_schedule{
      .recalculation_interval = 20ms,
      .cleanup_delay = 20ms,
  };

  ControllerKnowledgeMaintenanceService owner(
      database_path,
      [&]() { recalculation_count.fetch_add(1); },
      [&]() { cleanup_count.fetch_add(1); },
      short_schedule);
  ControllerKnowledgeMaintenanceService follower(
      database_path,
      []() {},
      []() {},
      short_schedule);

  Expect(owner.Start(), "the first controller must own the maintenance lease");
  Expect(!follower.Start(), "a second controller must not duplicate maintenance");
  std::this_thread::sleep_for(70ms);
  owner.Stop();
  Expect(recalculation_count.load() >= 1, "maintenance must recalculate usage indexes");
  Expect(cleanup_count.load() >= 1, "maintenance must clean unused data after recalculation");

  Expect(follower.Start(), "maintenance ownership must transfer after the owner stops");
  const auto stop_started = std::chrono::steady_clock::now();
  follower.Stop();
  Expect(
      std::chrono::steady_clock::now() - stop_started < 250ms,
      "maintenance shutdown must interrupt its wait");

  std::error_code error;
  std::filesystem::remove_all(root, error);
}

}  // namespace

int controller_knowledge_maintenance_service_tests() {
  TestSingleMaintenanceOwnerAndPromptShutdown();
  std::cout << "ok: controller-knowledge-maintenance-single-owner\n";
  return 0;
}
