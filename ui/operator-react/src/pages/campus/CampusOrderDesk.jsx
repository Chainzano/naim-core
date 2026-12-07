import { useCallback, useEffect, useState } from "react";
import { fetchJson } from "../../app/api.js";
import { ACTIVE_ROLLOUT_STATES, rolloutPath, waveSizes } from "../../campusActions.js";
import { officeApiPath } from "../../office.js";

const WAVES = [10, 25, 50, 100];
const SHOWN_ROLLOUTS = 4;

function useRollouts() {
  const [rollouts, setRollouts] = useState([]);
  const load = useCallback(async () => {
    try {
      const payload = await fetchJson(rolloutPath());
      setRollouts(payload.rollouts || []);
    } catch {
      // The list comes again with the next poll.
    }
  }, []);
  const active = rollouts.some((rollout) => ACTIVE_ROLLOUT_STATES.has(rollout.state));
  useEffect(() => {
    load();
    const timer = window.setInterval(load, active ? 3000 : 15000);
    return () => window.clearInterval(timer);
  }, [load, active]);
  return [rollouts, load];
}

function RolloutRow({ rollout, onControl }) {
  const share = rollout.total ? Math.round((rollout.sent / rollout.total) * 100) : 0;
  const active = ACTIVE_ROLLOUT_STATES.has(rollout.state);
  return (
    <li className={`campus-rollout is-${rollout.state}`}>
      <div className="campus-rollout-head">
        <strong title={rollout.text}>{rollout.text}</strong>
        <span className="campus-rollout-state">{rollout.state}</span>
      </div>
      <div className="campus-rollout-bar" role="progressbar" aria-label={`Rollout ${rollout.id}`} aria-valuemin={0} aria-valuemax={rollout.total} aria-valuenow={rollout.sent}>
        <i style={{ width: `${share}%` }} />
      </div>
      <p className="campus-muted">
        {rollout.sent} of {rollout.total} planes · wave {rollout.waves?.length || 0} of {waveSizes(rollout.total, rollout.wave_percent).length} · {rollout.failed} refused
        {rollout.reason ? ` · ${rollout.reason}` : ""}
      </p>
      {active ? (
        <div className="campus-actions" role="group" aria-label={`Control the rollout: ${rollout.text}`}>
          {rollout.state === "running" ? <button type="button" className="ghost-button" onClick={() => onControl(rollout, "pause")}>Pause</button> : null}
          {rollout.state === "paused" ? <button type="button" className="ghost-button" onClick={() => onControl(rollout, "resume")}>Resume</button> : null}
          <button type="button" className="ghost-button" onClick={() => onControl(rollout, "stop")}>Stop</button>
        </div>
      ) : null}
    </li>
  );
}

// The order desk gives a goal to the office of the selected plane, or to
// the offices of a district or of a filter result in waves.
export function CampusOrderDesk({ plane, district = "", districtPlanes = [], filterPlanes = null }) {
  const [text, setText] = useState("");
  const [busy, setBusy] = useState(false);
  const [message, setMessage] = useState({ text: "", error: false });
  const [mode, setMode] = useState("plane");
  const [wave, setWave] = useState(10);
  const [rollouts, reload] = useRollouts();

  const withOffice = (planes) => planes.filter((item) => item.office).map((item) => item.name);
  const targets = {
    plane: plane?.office ? [plane.name] : [],
    district: district ? withOffice(districtPlanes) : [],
    filter: filterPlanes ? withOffice(filterPlanes) : [],
  };
  const options = [
    { key: "plane", label: plane ? (plane.office ? plane.name : `${plane.name} has no office`) : "select a plane with an office" },
    ...(district ? [{ key: "district", label: `District ${district} · ${targets.district.length} offices` }] : []),
    ...(filterPlanes ? [{ key: "filter", label: `Filter result · ${targets.filter.length} offices` }] : []),
  ];
  const current = options.some((option) => option.key === mode) ? mode : "plane";
  const planes = targets[current];
  const many = current !== "plane";
  const waves = many && planes.length ? waveSizes(planes.length, wave) : [];

  useEffect(() => {
    setMessage({ text: "", error: false });
  }, [plane?.name, current]);

  const submit = async (event) => {
    event.preventDefault();
    const goal = text.trim();
    if (!planes.length || !goal) return;
    setBusy(true);
    try {
      if (many) {
        const rollout = await fetchJson(rolloutPath(), {
          method: "POST",
          body: JSON.stringify({ text: goal, planes, wave_percent: wave }),
        });
        setMessage({ text: `The goal goes to ${rollout.total} offices in ${waves.length} waves.`, error: false });
        reload();
      } else {
        await fetchJson(officeApiPath(planes[0], "goals"), { method: "POST", body: JSON.stringify({ text: goal, origin: "operator" }) });
        setMessage({ text: `The goal went to the office of ${planes[0]}.`, error: false });
      }
      setText("");
    } catch (failure) {
      setMessage({ text: failure?.message || "The office refused the goal.", error: true });
    } finally {
      setBusy(false);
    }
  };

  const control = async (rollout, action) => {
    try {
      await fetchJson(rolloutPath(rollout.id, action), { method: "POST", body: "{}" });
    } catch (failure) {
      setMessage({ text: failure?.message || "The rollout did not change.", error: true });
    }
    reload();
  };

  const shown = rollouts.filter((rollout) => ACTIVE_ROLLOUT_STATES.has(rollout.state)).concat(
    rollouts.filter((rollout) => !ACTIVE_ROLLOUT_STATES.has(rollout.state)),
  ).slice(0, SHOWN_ROLLOUTS);
  // The rollouts come before the desk: the desk sticks to the bottom of the page.
  return (
    <>
      {shown.length ? (
        <section className="campus-rollouts panel" aria-label="Rollouts">
          <span className="section-label">Rollouts</span>
          <ul>
            {shown.map((rollout) => <RolloutRow key={rollout.id} rollout={rollout} onControl={control} />)}
          </ul>
        </section>
      ) : null}
      <form className="campus-order-desk" onSubmit={submit} aria-label="Order desk">
        <div className="campus-order-target">
          {options.length > 1 ? (
            <>
              <label className="section-label" htmlFor="campus-goal-target">Goal for</label>
              <select id="campus-goal-target" value={current} disabled={busy} onChange={(event) => setMode(event.target.value)}>
                {options.map((option) => <option key={option.key} value={option.key}>{option.label}</option>)}
              </select>
            </>
          ) : (
            <>
              <span className="section-label">Goal for</span>
              <strong>{options[0].label}</strong>
            </>
          )}
        </div>
        <label className="sr-only" htmlFor="campus-goal-text">Goal text</label>
        <input
          id="campus-goal-text"
          value={text}
          disabled={!planes.length || busy}
          placeholder="Give a goal, for example: find the risks of the night and plan safe actions"
          onChange={(event) => setText(event.target.value)}
        />
        {many ? (
          <label className="campus-order-wave">
            <span>Waves of</span>
            <select value={wave} disabled={busy} onChange={(event) => setWave(Number(event.target.value))}>
              {WAVES.map((value) => <option key={value} value={value}>{value}%</option>)}
            </select>
          </label>
        ) : null}
        <button type="submit" className="primary-button" disabled={!planes.length || !text.trim() || busy}>
          {busy ? "Sending…" : many ? `Give goal to ${planes.length}` : "Give goal"}
        </button>
        {many && planes.length ? (
          <p className="campus-order-plan">
            {waves.length} {waves.length === 1 ? "wave" : "waves"} of up to {waves[0]} planes. The next wave goes 10 s after a wave in which at most 20% of the goals were refused; else the rollout pauses.
          </p>
        ) : null}
        {message.text ? (
          <p className={`campus-order-message ${message.error ? "is-error" : ""}`} role={message.error ? "alert" : "status"}>{message.text}</p>
        ) : null}
      </form>
    </>
  );
}
