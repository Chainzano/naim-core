import { useCallback, useEffect, useMemo, useState } from "react";
import { Link } from "react-router";
import { fetchJson, planePath } from "../../app/api.js";
import { planePagePath } from "../../app/routes.js";
import { campusPagePath, inboxGroups } from "../../campus.js";
import { allowListWithRule, buildRule, groupInbox, inboxPath, ruleMatches, ruleOptions } from "../../campusActions.js";

const PLANES_PER_GROUP = 6;
const ITEMS_PER_GROUP = 4;
const REFRESH_MS = 10000;

function plural(count, one, many) {
  return `${count} ${count === 1 ? one : many}`;
}

function planeCount(items) {
  return new Set(items.map((item) => item.plane)).size;
}

function resultText(verb, result) {
  const failed = (result.results || []).filter((item) => !item.ok);
  const head = `${verb} ${plural(result.done || 0, "item", "items")}.`;
  if (!failed.length) return head;
  const names = failed.slice(0, 3).map((item) => `${item.plane} (${item.error || item.status})`).join(", ");
  return `${head} ${failed.length} failed: ${names}${failed.length > 3 ? ", …" : ""}.`;
}

function useInbox(district) {
  const [inbox, setInbox] = useState({ items: [], planes: [], loaded: false, error: "" });
  const load = useCallback(async () => {
    try {
      const payload = await fetchJson(inboxPath(district));
      setInbox({ items: payload.items || [], planes: payload.planes || [], loaded: true, error: "" });
    } catch (failure) {
      setInbox((current) => ({ ...current, loaded: true, error: failure?.message || "The inbox is not available." }));
    }
  }, [district]);
  useEffect(() => {
    load();
    const timer = window.setInterval(load, REFRESH_MS);
    return () => window.clearInterval(timer);
  }, [load]);
  return [inbox, load];
}

// The form of a rule for a group of high-risk permits: the values of each
// argument that the rule allows.
function RuleForm({ group, busy, onSave, onCancel }) {
  const options = useMemo(() => ruleOptions(group.items), [group.items]);
  const [chosen, setChosen] = useState(() => Object.fromEntries(options.map((option) => [option.name, option.values])));
  const rule = buildRule(group.tool, chosen);
  const covered = group.items.filter((item) => ruleMatches(rule, item));
  const toggle = (name, value) =>
    setChosen((current) => {
      const values = current[name] || [];
      return { ...current, [name]: values.includes(value) ? values.filter((item) => item !== value) : [...values, value] };
    });
  return (
    <div className="campus-rule-form" role="group" aria-label={`Rule for ${group.tool}`}>
      <p>The rule lets the office run <code>{group.tool}</code> with these values without you. It goes into the policy of each plane; the office uses it after the next restart of the plane.</p>
      {options.length === 0 ? <p className="campus-muted">These actions have no arguments: the rule allows each call of the tool.</p> : null}
      {options.map((option) => (
        <fieldset key={option.name}>
          <legend>{option.name}</legend>
          {option.values.map((value) => (
            <label key={value} className="campus-check">
              <input type="checkbox" checked={(chosen[option.name] || []).includes(value)} onChange={() => toggle(option.name, value)} />
              <code>{value}</code>
            </label>
          ))}
        </fieldset>
      ))}
      <p className="campus-muted">The rule covers {plural(covered.length, "permit", "permits")} of {group.items.length} on {plural(planeCount(covered), "plane", "planes")}.</p>
      <div className="campus-actions">
        <button type="button" className="primary-button" disabled={busy || covered.length === 0} onClick={() => onSave(rule, covered)}>
          Save the rule and sign {covered.length}
        </button>
        <button type="button" className="ghost-button" disabled={busy} onClick={onCancel}>Cancel</button>
      </div>
    </div>
  );
}

function PermitGroup({ group, busy, onDecide, onRule }) {
  const [confirm, setConfirm] = useState("");
  const [ruleOpen, setRuleOpen] = useState(false);
  const normal = group.risk === "normal";
  const title = group.approvalKind === "role" ? "New roles" : group.tool || "Action";
  const ask = (decision) => setConfirm(decision);
  return (
    <section className="campus-inbox-bulk" aria-label={`${title}: ${plural(group.items.length, "permit", "permits")}`}>
      <div className="campus-inbox-head">
        <strong>{title}</strong>
        <span className={`campus-risk ${normal ? "" : "is-high"}`}>{normal ? "normal risk" : "high risk"}</span>
        <span>{plural(group.items.length, "permit", "permits")} · {plural(planeCount(group.items), "plane", "planes")}</span>
      </div>
      <ul className="campus-inbox-items">
        {group.items.slice(0, ITEMS_PER_GROUP).map((item) => (
          <li key={`${item.plane}:${item.id}`}>
            <Link to={`${planePagePath(item.plane)}?tab=office`}>{item.plane}</Link>
            <span className="campus-muted" title={item.text}>{item.text}</span>
            <span className="campus-item-actions">
              <button type="button" className="ghost-button" disabled={busy} onClick={() => onDecide([item], "approve")}>Sign</button>
              <button type="button" className="ghost-button" disabled={busy} onClick={() => onDecide([item], "reject")}>Reject</button>
            </span>
          </li>
        ))}
      </ul>
      {group.items.length > ITEMS_PER_GROUP ? <p className="campus-muted">and {group.items.length - ITEMS_PER_GROUP} more</p> : null}
      {confirm ? (
        <div className="campus-confirm" role="alert">
          <span>{confirm === "approve" ? "Sign" : "Reject"} {plural(group.items.length, "permit", "permits")} on {plural(planeCount(group.items), "plane", "planes")}?</span>
          <button type="button" className="primary-button" disabled={busy} onClick={() => { setConfirm(""); onDecide(group.items, confirm); }}>
            {confirm === "approve" ? "Sign" : "Reject"} {group.items.length}
          </button>
          <button type="button" className="ghost-button" onClick={() => setConfirm("")}>Cancel</button>
        </div>
      ) : ruleOpen ? (
        <RuleForm group={group} busy={busy} onCancel={() => setRuleOpen(false)} onSave={(rule, covered) => { setRuleOpen(false); onRule(rule, covered); }} />
      ) : (
        <div className="campus-actions">
          {normal && group.items.length > 1 ? <button type="button" className="primary-button" disabled={busy} onClick={() => ask("approve")}>Sign all {group.items.length}</button> : null}
          {!normal && group.approvalKind === "action" ? (
            <button type="button" className="primary-button" disabled={busy} onClick={() => setRuleOpen(true)}>Sign with a rule…</button>
          ) : null}
          {group.items.length > 1 ? <button type="button" className="ghost-button" disabled={busy} onClick={() => ask("reject")}>Reject all {group.items.length}</button> : null}
          {!normal ? <span className="campus-muted">High risk: sign one by one or with a rule.</span> : null}
        </div>
      )}
    </section>
  );
}

function QuestionGroup({ group, busy, onAnswer }) {
  const [text, setText] = useState("");
  const id = `campus-answer-${group.key.replace(/[^a-z0-9]/gi, "-").slice(0, 40)}`;
  return (
    <section className="campus-inbox-bulk" aria-label={`Question: ${plural(group.items.length, "goal", "goals")}`}>
      <div className="campus-inbox-head">
        <strong className="campus-question">{group.text}</strong>
        <span>{plural(group.items.length, "goal", "goals")} · {plural(planeCount(group.items), "plane", "planes")}</span>
      </div>
      <ul className="campus-inbox-items">
        {group.items.slice(0, ITEMS_PER_GROUP).map((item) => (
          <li key={`${item.plane}:${item.id}`}>
            <Link to={`${planePagePath(item.plane)}?tab=office`}>{item.plane}</Link>
            <span className="campus-muted" title={item.goal}>{item.goal}</span>
          </li>
        ))}
      </ul>
      {group.items.length > ITEMS_PER_GROUP ? <p className="campus-muted">and {group.items.length - ITEMS_PER_GROUP} more</p> : null}
      <form className="campus-answer" onSubmit={(event) => { event.preventDefault(); onAnswer(group.items, text.trim()).then((ok) => ok && setText("")); }}>
        <label htmlFor={id}>{group.items.length > 1 ? "One answer for all" : "Answer"}</label>
        <textarea id={id} rows={2} value={text} disabled={busy} onChange={(event) => setText(event.target.value)} />
        <button type="submit" className="primary-button" disabled={busy || !text.trim()}>
          {group.items.length > 1 ? `Answer all ${group.items.length}` : "Answer"}
        </button>
      </form>
    </section>
  );
}

// Permits and questions of the offices: groups of one kind with bulk
// actions, and one card for each district.
export function CampusInbox({ planes, district = "", total, onSelect, onClose }) {
  const [inbox, reload] = useInbox(district);
  const [busy, setBusy] = useState(false);
  const [message, setMessage] = useState({ text: "", error: false });
  const groups = useMemo(() => groupInbox(inbox.items), [inbox.items]);
  const districts = inboxGroups(planes);
  const hiddenPlanes = inbox.planes.filter((plane) => plane.shown < plane.pending_approvals + plane.open_questions).length;

  const run = async (work) => {
    setBusy(true);
    setMessage({ text: "", error: false });
    try {
      const text = await work();
      setMessage({ text, error: false });
      return true;
    } catch (failure) {
      const refused = failure?.payload?.error?.details?.items;
      const detail = refused?.length ? ` (${refused.slice(0, 3).map((item) => `${item.plane}: ${item.reason}`).join(", ")})` : "";
      setMessage({ text: `${failure?.message || "The request failed."}${detail}`, error: true });
      return false;
    } finally {
      setBusy(false);
      reload();
    }
  };
  const decide = (items, decision, rule = null) =>
    run(async () => {
      const result = await fetchJson(`${inboxPath()}/approvals`, {
        method: "POST",
        body: JSON.stringify({ decision, items: items.map(({ plane, id }) => ({ plane, id })), ...(rule ? { rule } : {}) }),
      });
      return resultText(decision === "approve" ? "Signed" : "Rejected", result);
    });
  const signWithRule = (rule, items) =>
    run(async () => {
      // The rule goes into the policy of each plane first: the controller
      // signs a group of high-risk permits only under a rule of the policy.
      for (const name of new Set(items.map((item) => item.plane))) {
        const plane = await fetchJson(planePath(name));
        const allow = allowListWithRule(plane?.desired_state_v2?.office, rule);
        if (allow) {
          await fetchJson(planePath(name), {
            method: "PATCH",
            body: JSON.stringify({ patch: { office: { policies: { dangerous: { allow } } } } }),
          });
        }
      }
      const result = await fetchJson(`${inboxPath()}/approvals`, {
        method: "POST",
        body: JSON.stringify({ decision: "approve", items: items.map(({ plane, id }) => ({ plane, id })), rule }),
      });
      return `${resultText("Signed", result)} The rule is in the policy of ${plural(planeCount(items), "plane", "planes")}; the offices use it after the next restart.`;
    });
  const answer = (items, text) =>
    run(async () => {
      const result = await fetchJson(`${inboxPath()}/answers`, {
        method: "POST",
        body: JSON.stringify({ text, items: items.map(({ plane, id }) => ({ plane, id })) }),
      });
      return resultText("Answered", result);
    });

  const empty = inbox.loaded && !groups.permits.length && !groups.questions.length;
  return (
    <aside className="campus-inspector campus-inbox panel" aria-labelledby="campus-inbox-title">
      <div className="campus-plate">
        <span className="section-label">Grouped</span>
        <h3 id="campus-inbox-title">Needs me · {total}</h3>
        <button type="button" className="ghost-button" onClick={onClose}>Close</button>
      </div>
      {message.text ? <p className={`campus-order-message ${message.error ? "is-error" : ""}`} role={message.error ? "alert" : "status"}>{message.text}</p> : null}
      {inbox.error ? <p className="campus-order-message is-error" role="alert">{inbox.error}</p> : null}
      {!inbox.loaded ? <p className="campus-muted" role="status">Loading the permits and questions…</p> : null}
      {empty ? <p className="campus-muted">Nothing needs you now.</p> : null}
      {groups.permits.length ? <h4 className="campus-inbox-title">Permits</h4> : null}
      {groups.permits.map((group) => (
        <PermitGroup key={group.key} group={group} busy={busy} onDecide={decide} onRule={signWithRule} />
      ))}
      {groups.questions.length ? <h4 className="campus-inbox-title">Questions</h4> : null}
      {groups.questions.map((group) => (
        <QuestionGroup key={group.key} group={group} busy={busy} onAnswer={answer} />
      ))}
      {hiddenPlanes ? (
        <p className="campus-muted">{plural(hiddenPlanes, "plane has", "planes have")} more items than an office reports here. Open its office for the rest.</p>
      ) : null}
      {districts.length ? <h4 className="campus-inbox-title">By district</h4> : null}
      {districts.map((group) => (
        <section key={group.district} className="campus-inbox-group" aria-label={`${group.district}: ${group.needs} items`}>
          <div className="campus-inbox-head">
            <strong>{group.district}</strong>
            <span>{group.approvals} permits · {group.questions} questions · {group.planes.length} planes</span>
          </div>
          <ul>
            {group.planes.slice(0, PLANES_PER_GROUP).map((plane) => (
              <li key={plane.name}>
                <button type="button" className="campus-link" onClick={() => onSelect(`plane:${plane.name}`)}>{plane.name}</button>
                <span className="campus-muted">
                  {plane.office?.pending_approvals || 0} permits, {plane.office?.open_questions || 0} questions
                </span>
                <Link to={`${planePagePath(plane.name)}?tab=office`}>Open office</Link>
              </li>
            ))}
          </ul>
          {group.planes.length > PLANES_PER_GROUP ? (
            <Link to={`${campusPagePath(group.district)}?q=needs`}>Show all {group.planes.length} planes</Link>
          ) : null}
        </section>
      ))}
    </aside>
  );
}
