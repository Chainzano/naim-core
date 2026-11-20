import { Area, AreaChart, YAxis } from "recharts";
import { compactBytes } from "../app/format.js";
import { buildMetricChartDomain } from "../app/telemetry.js";
import { ModelAcceptance } from "../ModelAcceptance.jsx";
import { modelLibraryQuantizationLabel } from "../modelLibrary.js";

export function ModelLibraryFacts({ item }) {
  const bytes = Number(item.size_bytes);
  const size = Number.isFinite(bytes) && bytes > 0 ? compactBytes(bytes) : "Not available";
  return (
    <dl className="model-library-facts">
      <div><dt>File size</dt><dd title="Total model files on disk; not runtime memory use">{size}</dd></div>
      <div><dt>Quantization</dt><dd>{modelLibraryQuantizationLabel(item.quantization)}</dd></div>
      <div><dt>Format</dt><dd>{item.format || "Not specified"}</dd></div>
      {item.model_status ? <div><dt>Training acceptance</dt><dd><ModelAcceptance acceptance={item.acceptance} status={item.model_status} /></dd></div> : null}
      {item.part_count > 1 ? <div><dt>Parts</dt><dd>{item.part_count}</dd></div> : null}
    </dl>
  );
}

export function statusDot(className) {
  return <span className={`status-dot ${className}`} aria-hidden="true" />;
}

export function EmptyState({ title, detail }) {
  return (
    <div className="empty-state">
      <div className="empty-state-title">{title}</div>
      {detail ? <div className="empty-state-detail">{detail}</div> : null}
    </div>
  );
}

export function OnboardingCard({ onCreatePlane }) {
  return (
    <section className="onboarding-card">
      <div className="section-label">First plane</div>
      <h3>Create a plane from the Web UI</h3>
      <p className="onboarding-copy">
        The platform is running. Create your first plane, paste a compact desired-state v2
        template, then stage and start it from the operator workflow.
      </p>
      <div className="onboarding-steps">
        <div>1. Open the plane editor.</div>
        <div>2. Paste or adjust the desired-state v2 JSON.</div>
        <div>3. Save the plane, then start it from Dashboard.</div>
      </div>
      <div className="toolbar">
        <button
          className="ghost-button"
          type="button"
          onClick={onCreatePlane}
        >
          New plane
        </button>
      </div>
    </section>
  );
}

export function MetricSparklineButton({ label, history, onOpen }) {
  const series = Array.isArray(history) ? history : [];
  if (series.length < 2) {
    return null;
  }
  const domain = buildMetricChartDomain(series);
  return (
    <button
      className="metric-sparkline-button"
      type="button"
      aria-label={`Open ${label} chart`}
      title={`Open ${label} chart`}
      onClick={onOpen}
    >
      <AreaChart width={76} height={24} data={series} margin={{ top: 2, right: 0, bottom: 2, left: 0 }}>
        <YAxis type="number" domain={domain} hide />
        <Area
          type="monotone"
          dataKey="value"
          stroke="rgba(255, 213, 94, 0.96)"
          fill="rgba(120, 190, 255, 0.18)"
          strokeWidth={1.8}
          isAnimationActive={false}
        />
      </AreaChart>
    </button>
  );
}

export function SummaryCard({ label, value, meta, history, onOpenTrend }) {
  return (
    <article className="summary-card">
      <div className="summary-label">{label}</div>
      <div className="summary-value-row">
        <div className="summary-value">{value}</div>
        <MetricSparklineButton label={label} history={history} onOpen={onOpenTrend} />
      </div>
      <div className="summary-meta">{meta}</div>
    </article>
  );
}
