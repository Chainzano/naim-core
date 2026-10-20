import React from "react";

const number = (value, digits = 2) => Number.isFinite(value)
  ? value.toLocaleString(undefined, { maximumFractionDigits: digits }) : "Not reported";
const gib = value => Number.isFinite(value) ? `${number(value / 1073741824)} GiB` : "Not reported";
const percent = value => Number.isFinite(value) ? `${number(value * 100, 4)}%` : "Not reported";

function Stat({ name, children }) {
  return <div><dt>{name}</dt><dd>{children}</dd></div>;
}

export default function TrainingModelReport({ report }) {
  const model = report.model || {};
  const pack = report.package || {};
  const precision = [...new Set((report.measurements || []).flatMap(row => Object.keys(row.precision || {})))];
  return <section className="training-model-report" aria-label="Model report">
    <h4>Model report</h4>
    {model.name && <p><strong>{model.name}</strong></p>}
    <dl className="training-run-stats">
      <Stat name="Package size">{gib(pack.size_bytes)}</Stat>
      <Stat name="Quantization">{pack.quantization === "none" ? "Not quantized" : pack.quantization || "Not reported"}</Stat>
      <Stat name="Loaded weight precision">{precision.length ? precision.join(", ") : "Not reported"}</Stat>
      {model.goal && <Stat name="Development goal">{model.goal.passed ? "Met" : "Not met"} · {number(model.goal.actual, 4)} / {number(model.goal.target, 4)}</Stat>}
    </dl>
    {(report.missing_measurements || []).length > 0 && <div role="note"><p>Some measurements are missing:</p><ul>{report.missing_measurements.map(message => <li key={message}>{message}</li>)}</ul></div>}
    {(report.measurements || []).map((row, index) => {
      const metrics = row.evaluation || {};
      const hardware = row.hardware || {};
      return <article className="training-model-measurement" key={`${row.job_id || index}:${row.split}`}>
        <h5>{row.node_name || "Node not reported"} · {row.split || "Check"}</h5>
        <p className="list-detail">{hardware.gpu_name || "GPU not reported"}{hardware.architecture ? ` · ${hardware.architecture}` : ""}</p>
        <dl className="training-run-stats">
          <Stat name="Peak process RAM">{gib(row.process_peak_rss_bytes ?? metrics.process_peak_rss_bytes)}</Stat>
          <Stat name="Peak GPU allocated">{gib(Number.isFinite(metrics.peak_allocated_mib) ? metrics.peak_allocated_mib * 1048576 : null)}</Stat>
          <Stat name="Peak GPU reserved">{gib(Number.isFinite(metrics.peak_reserved_mib) ? metrics.peak_reserved_mib * 1048576 : null)}</Stat>
          <Stat name="Loading and warmup">{Number.isFinite(row.load_and_warmup_seconds) ? `${number(row.load_and_warmup_seconds)} s` : "Not reported"}</Stat>
        </dl>
        {Object.entries(metrics.languages || {}).map(([language, measured]) => <section key={language} aria-label={`${language} speech measurements`}>
          <h6>{language} · {number(measured.clips, 0)} recordings</h6>
          <dl className="training-run-stats">
            <Stat name="Word error rate">{percent(measured.wer)}</Stat>
            <Stat name="Character error rate">{percent(measured.cer)}</Stat>
            <Stat name="Audio processing speed">{measured.real_time_factor > 0 ? `${number(1 / measured.real_time_factor)}× real time` : "Not reported"}</Stat>
            <Stat name="95th percentile latency">{Number.isFinite(measured.latency_p95_seconds) ? `${number(measured.latency_p95_seconds * 1000)} ms` : "Not reported"}</Stat>
          </dl>
        </section>)}
        {!metrics.languages && <dl className="training-run-stats">{Object.entries(metrics).filter(([, value]) => Number.isFinite(value)).map(([key, value]) => <Stat key={key} name={key.replaceAll("_", " ")}>{number(value, 6)}</Stat>)}</dl>}
        {metrics.invalid_source_audio > 0 && <p className="list-detail">Invalid audio included in scoring: {number(metrics.invalid_source_audio, 0)}. References were retained with empty hypotheses.</p>}
      </article>;
    })}
    <p className="list-detail">{report.memory_scope}</p>
  </section>;
}
