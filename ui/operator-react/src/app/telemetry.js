import { AUTO_REFRESH_MS, METRIC_HISTORY_MAX_POINTS } from "./constants.js";

export function summarizeGlobalObservations(items) {
  return (items || []).reduce(
    (summary, observation) => {
      const cpu = observation?.cpu_telemetry?.summary || {};
      const gpu = observation?.gpu_telemetry?.summary || {};
      const network = observation?.network_telemetry?.summary || {};
      const disk = observation?.disk_telemetry?.summary || {};
      const status = String(observation?.status || "").toLowerCase();
      if (status !== "stale" && status !== "failed" && status !== "error") {
        summary.healthyNodes += 1;
      }
      if (
        observation?.runtime_status?.available !== true &&
        observation?.instance_runtimes?.available !== true
      ) {
        summary.missingRuntime += 1;
      }
      summary.cpuLoadHostCount += 1;
      summary.totalCpuLoad1m += Number(cpu.loadavg_1m || 0);
      summary.totalMemoryBytes += Number(cpu.total_memory_bytes || 0);
      summary.usedMemoryBytes += Number(cpu.used_memory_bytes || 0);
      summary.totalGpuVramMb += Number(gpu.total_vram_mb || 0);
      summary.usedGpuVramMb += Number(gpu.used_vram_mb || 0);
      summary.gpuDeviceCount += Number(gpu.device_count || 0);
      if (cpu.temperature_available) {
        summary.cpuTemperatureHostCount += 1;
        summary.maxCpuTemperatureC = Math.max(
          summary.maxCpuTemperatureC,
          Number(cpu.max_temperature_c || cpu.temperature_c || 0),
        );
      }
      if (Number(gpu.temperature_device_count || 0) > 0) {
        summary.gpuTemperatureDeviceCount += Number(gpu.temperature_device_count || 0);
        summary.maxGpuTemperatureC = Math.max(
          summary.maxGpuTemperatureC,
          Number(gpu.hottest_temperature_c || 0),
        );
      }
      summary.networkRxBytes += Number(network.rx_bytes || 0);
      summary.networkTxBytes += Number(network.tx_bytes || 0);
      summary.diskReadBytes += Number(disk.read_bytes || 0);
      summary.diskWriteBytes += Number(disk.write_bytes || 0);
      summary.diskUsedBytes += Number(disk.used_bytes || 0);
      summary.diskTotalBytes += Number(disk.total_bytes || 0);
      return summary;
    },
    {
      healthyNodes: 0,
      missingRuntime: 0,
      cpuLoadHostCount: 0,
      totalCpuLoad1m: 0,
      totalMemoryBytes: 0,
      usedMemoryBytes: 0,
      totalGpuVramMb: 0,
      usedGpuVramMb: 0,
      gpuDeviceCount: 0,
      cpuTemperatureHostCount: 0,
      maxCpuTemperatureC: 0,
      gpuTemperatureDeviceCount: 0,
      maxGpuTemperatureC: 0,
      networkRxBytes: 0,
      networkTxBytes: 0,
      diskReadBytes: 0,
      diskWriteBytes: 0,
      diskUsedBytes: 0,
      diskTotalBytes: 0,
    },
  );
}

export function appendMetricHistory(previousHistory, samples, timestamp = Date.now()) {
  const nextHistory = { ...previousHistory };
  for (const [key, sample] of Object.entries(samples || {})) {
    if (!sample || !Number.isFinite(sample.value)) {
      continue;
    }
    const currentSeries = Array.isArray(previousHistory[key]) ? previousHistory[key] : [];
    const nextPoint = {
      ts: timestamp,
      value: Number(sample.value),
    };
    const lastPoint = currentSeries[currentSeries.length - 1];
    if (
      lastPoint &&
      lastPoint.value === nextPoint.value &&
      timestamp - lastPoint.ts < AUTO_REFRESH_MS - 250
    ) {
      nextHistory[key] = currentSeries;
      continue;
    }
    nextHistory[key] = [...currentSeries, nextPoint].slice(-METRIC_HISTORY_MAX_POINTS);
  }
  return nextHistory;
}

export function buildServerMetricSamples(summary, observedNodeCount) {
  return {
    "server.healthy_hosts": { value: Number(summary?.healthyNodes || 0) },
    "server.cpu_load_1m": { value: Number(summary?.totalCpuLoad1m || 0) },
    "server.used_gpu_vram_mb": { value: Number(summary?.usedGpuVramMb || 0) },
    "server.used_memory_bytes": { value: Number(summary?.usedMemoryBytes || 0) },
    "server.max_cpu_temp_c": { value: Number(summary?.maxCpuTemperatureC || 0) },
    "server.max_gpu_temp_c": { value: Number(summary?.maxGpuTemperatureC || 0) },
    "server.network_tx_bytes": { value: Number(summary?.networkTxBytes || 0) },
    "server.disk_write_bytes": { value: Number(summary?.diskWriteBytes || 0) },
    "server.missing_runtime": { value: Number(summary?.missingRuntime || 0) },
    "server.observed_nodes": { value: Number(observedNodeCount || 0) },
  };
}

export function buildPlaneMetricSamples({
  planeName,
  readyNodes,
  observedInstanceCount,
  rolloutActions,
  alertCount,
  missingRuntimeNodes,
}) {
  if (!planeName) {
    return {};
  }
  const prefix = `plane.${planeName}`;
  return {
    [`${prefix}.ready_nodes`]: { value: Number(readyNodes || 0) },
    [`${prefix}.observed_instances`]: { value: Number(observedInstanceCount || 0) },
    [`${prefix}.rollout_actions`]: { value: Number(rolloutActions || 0) },
    [`${prefix}.alerts`]: { value: Number(alertCount || 0) },
    [`${prefix}.missing_runtime_nodes`]: { value: Number(missingRuntimeNodes || 0) },
  };
}

export function formatMetricHistoryTimestamp(ts) {
  const date = new Date(ts);
  const pad = (value) => String(value).padStart(2, "0");
  return `${pad(date.getHours())}:${pad(date.getMinutes())}:${pad(date.getSeconds())}`;
}

export function formatMetricChartValue(value, formatter) {
  if (typeof formatter === "function") {
    return formatter(value);
  }
  return String(value);
}

export function buildMetricChartDomain(history) {
  const values = (Array.isArray(history) ? history : [])
    .map((entry) => Number(entry?.value))
    .filter((value) => Number.isFinite(value));
  if (values.length === 0) {
    return [0, 1];
  }

  const minValue = Math.min(...values);
  const maxValue = Math.max(...values);
  if (Math.abs(maxValue - minValue) < 1e-9) {
    const padding = Math.max(Math.abs(maxValue) * 0.05, 1);
    const lowerBound = minValue >= 0 ? Math.max(0, minValue - padding) : minValue - padding;
    return [lowerBound, maxValue + padding];
  }

  const spread = maxValue - minValue;
  const magnitude = Math.max(Math.abs(minValue), Math.abs(maxValue), 1);
  const padding = Math.max(
    spread * 0.12,
    Math.min(magnitude * 0.0025, spread),
    0.05,
  );
  const lowerBound = minValue >= 0 ? Math.max(0, minValue - padding) : minValue - padding;
  const upperBound = maxValue + padding;
  if (Math.abs(upperBound - lowerBound) < 1e-9) {
    return [lowerBound, lowerBound + 1];
  }
  return [lowerBound, upperBound];
}
