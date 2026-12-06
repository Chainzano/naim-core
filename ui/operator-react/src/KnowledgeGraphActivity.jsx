import React, { useEffect, useRef, useState } from "react";
import { reportUnauthorized } from "./app/api.js";
import { appendActivity } from "./knowledgeGraphActivity.js";

export function KnowledgeGraphActivity({ api, onEvents, onReset, motion }) {
  const [history, setHistory] = useState([]);
  const [requestId, setRequestId] = useState("");
  const [paused, setPaused] = useState(false);
  const [replaying, setReplaying] = useState(false);
  const [speed, setSpeed] = useState(1);
  const [gap, setGap] = useState(false);
  const [failure, setFailure] = useState(false);
  const [status, setStatus] = useState("Connecting");
  const cursor = useRef({ stream_id: "", since_sequence: 0 });
  const callbacks = useRef({ onEvents, onReset, requestId });
  const replayTimer = useRef(0);
  callbacks.current = { onEvents, onReset, requestId };
  useEffect(() => {
    cursor.current = { stream_id: "", since_sequence: 0 };
    setHistory([]);
    setReplaying(false);
    setPaused(false);
    setGap(false);
    setFailure(false);
    setRequestId("");
    callbacks.current.onReset?.();
    return () => clearTimeout(replayTimer.current);
  }, [api]);
  useEffect(() => {
    if (paused || replaying) {
      setStatus(replaying ? "Replay" : "Paused");
      return undefined;
    }
    let stopped = false,
      timer = 0,
      controller = null;
    async function poll() {
      let delay = 1000;
      if (!document.hidden) {
        controller = new AbortController();
        try {
          const response = await fetch(`${api}/graph-activity`, {
            method: "POST",
            signal: controller.signal,
            headers: { "Content-Type": "application/json" },
            body: JSON.stringify({ ...cursor.current, limit: 512 }),
          });
          reportUnauthorized(response.status);
          if (!response.ok) throw new Error("Activity unavailable");
          const result = await response.json();
          if (stopped) return;
          const incoming = Array.isArray(result.events) ? result.events : [];
          if (
            cursor.current.stream_id &&
            cursor.current.stream_id !== result.stream_id
          )
            callbacks.current.onReset?.();
          cursor.current = {
            stream_id: result.stream_id,
            since_sequence: result.next_sequence,
          };
          setGap((previous) => previous || Boolean(result.gap));
          setFailure(false);
          setStatus("Live");
          setHistory((previous) =>
            appendActivity(previous, incoming, result.stream_id),
          );
          const filter = callbacks.current.requestId;
          callbacks.current.onEvents(
            incoming.filter((event) => !filter || event.request_id === filter),
          );
          if (incoming.length) delay = 250;
        } catch (error) {
          if (!stopped && error.name !== "AbortError") {
            setFailure(true);
            setStatus("Disconnected");
            delay = 2000;
          }
        }
      }
      if (!stopped) timer = setTimeout(poll, delay);
    }
    poll();
    return () => {
      stopped = true;
      clearTimeout(timer);
      controller?.abort();
    };
  }, [api, paused, replaying]);
  function stopReplay() {
    clearTimeout(replayTimer.current);
    setReplaying(false);
  }
  function replay() {
    clearTimeout(replayTimer.current);
    setReplaying(true);
    callbacks.current.onReset?.();
    const events = history.filter(
      (event) => !requestId || event.request_id === requestId,
    );
    const start = events[0]?.occurred_at_ms || 0;
    const clock = performance.now();
    let index = 0;
    function next() {
      const elapsed = (performance.now() - clock) * speed;
      const batch = [];
      while (
        index < events.length &&
        events[index].occurred_at_ms - start <= elapsed
      )
        batch.push(events[index++]);
      if (batch.length) callbacks.current.onEvents(batch);
      if (index < events.length) replayTimer.current = setTimeout(next, 30);
      else replayTimer.current = setTimeout(() => setReplaying(false), 750);
    }
    if (motion) next();
    else {
      callbacks.current.onEvents(events);
      setReplaying(false);
    }
  }
  const requests = [...new Set(history.map((event) => event.request_id))].slice(
    -100,
  );
  const selected = history.filter(
    (event) => !requestId || event.request_id === requestId,
  );
  return (
    <section
      className="knowledge-graph-activity"
      aria-label="Retrieval activity"
    >
      <div className="knowledge-graph-activity-controls">
        <span
          className={`knowledge-graph-activity-state ${failure ? "is-disconnected" : ""}`}
        >
          {status}
        </span>
        <label>
          Request
          <select
            aria-label="Request"
            value={requestId}
            onChange={(event) => {
              stopReplay();
              setRequestId(event.target.value);
              callbacks.current.onReset?.();
            }}
          >
            <option value="">Recent requests</option>
            {requests.map((id) => (
              <option key={id} value={id}>
                {id}
              </option>
            ))}
          </select>
        </label>
        <button
          type="button"
          className="ghost-button"
          onClick={() => {
            stopReplay();
            callbacks.current.onReset?.();
            setPaused((value) => !value);
          }}
        >
          {paused ? "Resume activity" : "Pause activity"}
        </button>
        <button
          type="button"
          className="ghost-button"
          disabled={!selected.length}
          onClick={replaying ? stopReplay : replay}
        >
          {replaying ? "Stop replay" : "Replay request"}
        </button>
        <label>
          Replay speed
          <select
            aria-label="Replay speed"
            value={speed}
            onChange={(event) => {
              stopReplay();
              setSpeed(Number(event.target.value));
            }}
          >
            <option value={0.5}>0.5×</option>
            <option value={1}>1×</option>
            <option value={2}>2×</option>
          </select>
        </label>
        <span>{selected.length} retained events</span>
      </div>
      {gap && (
        <p>
          Some activity is missing because the runtime restarted or the history
          limit was reached.
        </p>
      )}
      {failure && <p>Unable to load activity. Reconnecting automatically.</p>}
      {!history.length && !failure && (
        <p>
          Waiting for a model request to read knowledge. Graph inspection does
          not create model activity.
        </p>
      )}
      {selected.length > 0 && (
        <details>
          <summary>Read activity records</summary>
          <ol>
            {selected.slice(-100).map((event) => (
              <li key={event.event_id}>
                {event.type} ·{" "}
                {event.block_id || event.relation_id || event.request_id}
              </li>
            ))}
          </ol>
        </details>
      )}
    </section>
  );
}
