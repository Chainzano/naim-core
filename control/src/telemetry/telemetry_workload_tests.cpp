#include "naim/control/telemetry/telemetry_live_store.h"

#include <cmath>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void ExpectClose(float actual, float expected, const std::string& context) {
  Expect(std::abs(actual - expected) <= 1e-4f,
         context + " expected " + std::to_string(expected) + " got " +
             std::to_string(actual));
}

void ExpectFinite(const naim::HostTotalTelemetryFrame& frame,
                  const std::string& context) {
  for (const auto value:
       {frame.cpu, frame.gpu, frame.disk, frame.min, frame.max}) {
    Expect(std::isfinite(value), context + " must not contain NaN/inf");
  }
}

naim::HostTelemetryFrame MakeFrame(const std::string& node_name,
                                   std::uint64_t sequence) {
  naim::HostTelemetryFrame frame;
  frame.node_name = node_name;
  frame.node_id = node_name;
  frame.plane_name = "plane-a";
  frame.plane_id = "plane-a";
  frame.schema_version = "host.telemetry.v2";
  frame.source = "hostd";
  frame.sequence = sequence;
  frame.sampled_at = "2026-05-04 12:00:00";
  frame.collected_at = frame.sampled_at;
  frame.expires_at = "2026-05-04 12:00:10";
  frame.monotonic_ms = sequence;
  frame.monotonic_timestamp_ms = sequence;
  frame.lane = "fast";
  return frame;
}

void SetMemory(naim::HostTelemetryFrame* frame, std::uint64_t total,
               std::uint64_t available) {
  frame->cpu.total_memory_bytes = total;
  frame->cpu.available_memory_bytes = available;
  frame->cpu.used_memory_bytes = total >= available ? total - available : 0;
}

void AddGpu(naim::HostTelemetryFrame* frame, int total_vram_mb,
            int used_vram_mb) {
  naim::GpuDeviceTelemetry gpu;
  gpu.gpu_device = "0";
  gpu.total_vram_mb = total_vram_mb;
  gpu.used_vram_mb = used_vram_mb;
  gpu.free_vram_mb =
      total_vram_mb >= used_vram_mb ? total_vram_mb - used_vram_mb : 0;
  frame->gpu.devices.push_back(gpu);
}

void AddDisk(naim::HostTelemetryFrame* frame, std::uint64_t total_bytes,
             std::uint64_t used_bytes) {
  naim::DiskTelemetryRecord disk;
  disk.disk_name = "root";
  disk.plane_name = "plane-a";
  disk.node_name = frame->node_name;
  disk.mount_point = "/tmp";
  disk.runtime_state = "mounted";
  disk.health = "healthy";
  disk.total_bytes = total_bytes;
  disk.used_bytes = used_bytes;
  disk.free_bytes = total_bytes >= used_bytes ? total_bytes - used_bytes : 0;
  frame->disk.items.push_back(disk);
}

void TestZeroDenominatorsNeverProduceNanInf() {
  auto& store = naim::controller::TelemetryLiveStore::Instance();
  store.ResetForTests();

  auto frame = MakeFrame("node-zero", 1);
  // All three dimensions report zero totals: the old code produced
  // 0/0 (NaN) and 1 - 0/0 (+inf) contributions here.
  SetMemory(&frame, 0, 0);
  AddGpu(&frame, 0, 0);
  AddDisk(&frame, 0, 0);
  Expect(store.Upsert(frame), "frame with zero totals should be stored");

  const auto total = store.BuildTotalWorkload();
  ExpectFinite(total, "BuildTotalWorkload with zero totals");

  const auto node = store.BuildNodeWorkload("node-zero");
  Expect(node.has_value(), "known node should have a workload");
  ExpectFinite(*node, "BuildNodeWorkload with zero totals");
  std::cout << "ok: telemetry-workload-zero-denominators\n";
}

void TestHealthyAggregationMatchesHandComputation() {
  auto& store = naim::controller::TelemetryLiveStore::Instance();
  store.ResetForTests();

  auto node_a = MakeFrame("node-a", 1);
  SetMemory(&node_a, 100, 50);  // cpu = 1 - 50/100 = 0.5
  AddGpu(&node_a, 100, 25);     // gpu = 25/100 = 0.25
  AddDisk(&node_a, 100, 25);    // disk = 25/100 = 0.25
  auto node_b = MakeFrame("node-b", 2);
  SetMemory(&node_b, 200, 100);  // cpu = 1 - 100/200 = 0.5
  AddGpu(&node_b, 100, 50);      // gpu = 50/100 = 0.5
  AddGpu(&node_b, 200, 200);     // gpu = 200/200 = 1.0
  AddDisk(&node_b, 100, 50);     // disk = 50/100 = 0.5
  Expect(store.Upsert(node_a), "node-a frame should be stored");
  Expect(store.Upsert(node_b), "node-b frame should be stored");

  const auto total = store.BuildTotalWorkload();
  ExpectClose(total.cpu, 0.5f, "controller cpu");
  ExpectClose(total.gpu, (0.25f + 0.5f + 1.0f) / 3.0f, "controller gpu");
  ExpectClose(total.disk, (0.25f + 0.5f) / 2.0f, "controller disk");
  ExpectClose(total.max, std::max({total.cpu, total.gpu, total.disk}),
              "controller max");
  ExpectClose(total.min, std::min({total.cpu, total.gpu, total.disk}),
              "controller min");

  const auto node_b_workload = store.BuildNodeWorkload("node-b");
  Expect(node_b_workload.has_value(), "node-b should have a workload");
  ExpectClose(node_b_workload->cpu, 0.5f, "node-b cpu");
  ExpectClose(node_b_workload->gpu, (0.5f + 1.0f) / 2.0f, "node-b gpu");
  ExpectClose(node_b_workload->disk, 0.5f, "node-b disk");
  ExpectClose(node_b_workload->max, 0.75f, "node-b max");
  ExpectClose(node_b_workload->min, 0.5f, "node-b min");
  std::cout << "ok: telemetry-workload-healthy-aggregation\n";
}

void TestMissingDimensionsAreSkippedNotZeroed() {
  auto& store = naim::controller::TelemetryLiveStore::Instance();
  store.ResetForTests();

  auto node_a = MakeFrame("node-a", 1);
  SetMemory(&node_a, 100, 50);  // cpu = 0.5
  auto node_b = MakeFrame("node-b", 2);
  // node-b reports no memory totals at all: it must not pull the cpu average
  // toward zero, it must be skipped.
  SetMemory(&node_b, 0, 0);
  Expect(store.Upsert(node_a), "node-a frame should be stored");
  Expect(store.Upsert(node_b), "node-b frame should be stored");

  const auto total = store.BuildTotalWorkload();
  ExpectClose(total.cpu, 0.5f, "cpu average should skip nodes without data");

  const auto node_b_workload = store.BuildNodeWorkload("node-b");
  Expect(node_b_workload.has_value(), "node-b should have a workload");
  ExpectFinite(*node_b_workload, "node-b without memory data");
  ExpectClose(node_b_workload->cpu, 0.0f,
              "node without memory data reports cpu as 0 (no data)");
  std::cout << "ok: telemetry-workload-missing-dimensions-skipped\n";
}

void TestUnknownNodeAndEmptyStore() {
  auto& store = naim::controller::TelemetryLiveStore::Instance();
  store.ResetForTests();

  Expect(!store.BuildNodeWorkload("node-missing").has_value(),
         "unknown node should have no workload");

  const auto total = store.BuildTotalWorkload();
  ExpectFinite(total, "empty store");
  ExpectClose(total.cpu, 0.0f, "empty store cpu");
  ExpectClose(total.gpu, 0.0f, "empty store gpu");
  ExpectClose(total.disk, 0.0f, "empty store disk");
  std::cout << "ok: telemetry-workload-unknown-node-empty-store\n";
}

// __CHUNK2__

}  // namespace

int telemetry_workload_tests() {
  TestZeroDenominatorsNeverProduceNanInf();
  TestHealthyAggregationMatchesHandComputation();
  TestMissingDimensionsAreSkippedNotZeroed();
  TestUnknownNodeAndEmptyStore();
  return 0;
}
