import { useCallback, useEffect, useRef, useState } from "react";
import { fetchJson } from "./api.js";
import { CAMPUS_REFRESH_MS, campusApiPath, emptyCampus, mergeCampus } from "../campus.js";

// Keeps a copy of GET /api/v1/campus. The first request gets all entries;
// later requests get only the changes. A controller event also refreshes it.
export function useCampus(eventKey) {
  const [campus, setCampus] = useState(emptyCampus);
  const [error, setError] = useState("");
  const campusRef = useRef(campus);
  const busyRef = useRef(false);

  const refresh = useCallback(async () => {
    if (busyRef.current) return;
    busyRef.current = true;
    try {
      const payload = await fetchJson(campusApiPath(campusRef.current));
      campusRef.current = mergeCampus(campusRef.current, payload);
      setCampus(campusRef.current);
      setError("");
    } catch (failure) {
      setError(failure?.message || "The campus is not available.");
    } finally {
      busyRef.current = false;
    }
  }, []);

  useEffect(() => {
    refresh();
    // A hidden tab does not poll; it asks again when it is visible.
    const timer = window.setInterval(() => {
      if (!document.hidden) refresh();
    }, CAMPUS_REFRESH_MS);
    const onVisible = () => {
      if (!document.hidden) refresh();
    };
    document.addEventListener("visibilitychange", onVisible);
    return () => {
      window.clearInterval(timer);
      document.removeEventListener("visibilitychange", onVisible);
    };
  }, [refresh]);

  useEffect(() => {
    if (eventKey) refresh();
  }, [eventKey, refresh]);

  return { campus, error, refresh };
}
