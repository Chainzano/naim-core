import { useCallback, useEffect, useState } from "react";
import { fetchJson } from "./api.js";
import { eventsChangeState, mergeLog, officeApiPath } from "../office.js";

// The event request waits this long for new events of the office.
const EVENT_WAIT_MS = 20000;
const RETRY_MS = 5000;
// The controller does not hold the event request of an office on a remote
// node, so an empty answer can come at once. Then the next request waits.
const QUICK_POLL_PAUSE_MS = 2000;
const LOG_LIMIT = 100;
const EMPTY = { plane: "", state: null, log: [], error: "" };

// Resolves when the page is visible or when `signal` aborts. A hidden page
// does not read the office.
function pageVisible(signal) {
  return new Promise((resolve) => {
    if (document.visibilityState !== "hidden" || signal.aborted) {
      resolve();
      return;
    }
    const done = () => {
      document.removeEventListener("visibilitychange", check);
      signal.removeEventListener("abort", done);
      resolve();
    };
    const check = () => {
      if (document.visibilityState !== "hidden") done();
    };
    document.addEventListener("visibilitychange", check);
    signal.addEventListener("abort", done);
  });
}

// The state and the shared log of a plane office. The hook reads the state,
// then waits for the office events and reads the state again after each event
// that changes it. Thus a task of a few seconds is not lost between two reads.
// One stream serves the building section and the Office tab of the plane page.
// The data is kept with the name of its plane: an answer for another plane is
// dropped, and the hook gives no data of the last plane after a plane change.
export function useOfficeStream(planeName, enabled) {
  const [stream, setStream] = useState(EMPTY);

  // Changes the data only while it belongs to this plane. A change that gives
  // null keeps the data as it is, so the page does not draw again.
  const update = useCallback(
    (change) => setStream((current) => {
      if (current.plane !== planeName) return current;
      const patch = change(current);
      return patch ? { ...current, ...patch } : current;
    }),
    [planeName],
  );

  const refresh = useCallback(
    async (signal) => {
      const next = await fetchJson(officeApiPath(planeName), signal ? { signal } : undefined);
      update(() => ({ state: next }));
      return next;
    },
    [planeName, update],
  );

  useEffect(() => {
    setStream((current) => (current.plane === planeName ? current : { ...EMPTY, plane: planeName }));
    if (!enabled) return undefined;
    let stopped = false;
    const controller = new AbortController();
    const { signal } = controller;
    const wait = (ms) => new Promise((resolve) => window.setTimeout(resolve, ms));
    (async () => {
      let after = null;
      while (!stopped) {
        try {
          await pageVisible(signal);
          if (stopped) return;
          if (after === null) {
            const first = await refresh(signal);
            const history = await fetchJson(officeApiPath(planeName, `log?limit=${LOG_LIMIT}`), { signal });
            if (stopped) return;
            update(() => ({ log: mergeLog([], history.log || []), error: "" }));
            after = first.last_seq || 0;
          }
          const asked = Date.now();
          const batch = await fetchJson(officeApiPath(planeName, `events?after=${after}&wait_ms=${EVENT_WAIT_MS}`), { signal });
          if (stopped) return;
          const events = batch.events || [];
          after = batch.last_seq ?? after;
          update((current) => (current.error ? { error: "" } : null));
          if (events.length === 0) {
            if (Date.now() - asked < QUICK_POLL_PAUSE_MS) await wait(QUICK_POLL_PAUSE_MS);
            continue;
          }
          update((current) => ({ log: mergeLog(current.log, events) }));
          if (eventsChangeState(events)) await refresh(signal);
        } catch (failure) {
          if (stopped || failure?.name === "AbortError") return;
          update(() => ({ error: failure?.message || "The office does not answer." }));
          // The next pass reads the state and the log again.
          after = null;
          await wait(RETRY_MS);
        }
      }
    })();
    return () => {
      stopped = true;
      controller.abort();
    };
  }, [planeName, enabled, refresh, update]);

  const current = stream.plane === planeName ? stream : EMPTY;
  return { state: current.state, log: current.log, error: current.error, refresh };
}
