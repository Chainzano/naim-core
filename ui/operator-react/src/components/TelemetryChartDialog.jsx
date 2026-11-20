import { CartesianGrid, Line, LineChart, ResponsiveContainer, Tooltip, XAxis, YAxis } from "recharts";
import { buildMetricChartDomain, formatMetricChartValue, formatMetricHistoryTimestamp } from "../app/telemetry.js";
import { ActionIcon } from "./ActionIcon.jsx";

export function TelemetryChartDialog({ chart, onClose }) {
  if (!chart?.open) {
    return null;
  }
  const series = Array.isArray(chart.data) ? chart.data : [];
  const domain = buildMetricChartDomain(series);
  return (
    <div className="modal-backdrop" role="presentation" onClick={onClose}>
      <section
        className="modal-card telemetry-chart-modal"
        role="dialog"
        aria-modal="true"
        aria-labelledby="telemetry-chart-title"
        onClick={(event) => event.stopPropagation()}
      >
        <div className="panel-header">
          <div>
            <div className="section-label">Telemetry history</div>
            <h2 id="telemetry-chart-title">{chart.title}</h2>
          </div>
          <button
            className="ghost-button compact-button icon-button"
            type="button"
            aria-label="Close chart"
            title="Close chart"
            onClick={onClose}
          >
            <ActionIcon kind="close" />
          </button>
        </div>
        <p className="editor-copy">{chart.meta || "Live metric history from controller polling."}</p>
        <div className="telemetry-chart-shell">
          <ResponsiveContainer width="100%" height="100%" minWidth={1} minHeight={1}>
            <LineChart data={series}>
              <CartesianGrid stroke="rgba(120, 190, 255, 0.12)" vertical={false} />
              <XAxis
                dataKey="ts"
                tickFormatter={formatMetricHistoryTimestamp}
                stroke="rgba(174, 194, 224, 0.56)"
                minTickGap={28}
              />
              <YAxis
                stroke="rgba(174, 194, 224, 0.56)"
                domain={domain}
                allowDataOverflow
                tickFormatter={(value) => formatMetricChartValue(value, chart.valueFormatter)}
                width={72}
              />
              <Tooltip
                formatter={(value) => formatMetricChartValue(value, chart.valueFormatter)}
                labelFormatter={formatMetricHistoryTimestamp}
                contentStyle={{
                  borderRadius: 2,
                  border: "1px solid rgba(120, 190, 255, 0.18)",
                  background: "var(--panel-strong)",
                }}
              />
              <Line
                type="monotone"
                dataKey="value"
                stroke="rgba(255, 213, 94, 0.96)"
                strokeWidth={2.4}
                dot={false}
                activeDot={{ r: 4 }}
                isAnimationActive={false}
              />
            </LineChart>
          </ResponsiveContainer>
        </div>
      </section>
    </div>
  );
}
