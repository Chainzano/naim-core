import { createContext, useCallback, useContext, useEffect, useMemo, useRef, useState } from "react";

const FeedbackContext = createContext(null);

export function errorMessage(error) {
  return error?.message || String(error);
}

function normalizeRequest(type, options, defaultValue) {
  const base = typeof options === "string" ? { message: options } : { ...options };
  if (type === "prompt" && defaultValue !== undefined && base.defaultValue === undefined) {
    base.defaultValue = defaultValue;
  }
  return { type, ...base };
}

// Holds the page notice banner and the confirm and prompt dialogs.
export function FeedbackProvider({ children }) {
  const [notice, setNotice] = useState(null);
  const [request, setRequest] = useState(null);

  const ask = useCallback(
    (type, options, defaultValue) =>
      new Promise((resolve) => {
        // A new question cancels a question that is still open.
        setRequest((previous) => {
          previous?.resolve(previous.type === "prompt" ? null : false);
          return { ...normalizeRequest(type, options, defaultValue), resolve };
        });
      }),
    [],
  );
  const showError = useCallback((error) => setNotice({ kind: "error", text: errorMessage(error) }), []);
  // "page" is the path of the page that the notice is for.
  const showSuccess = useCallback((text, page) => setNotice({ kind: "success", text, page }), []);
  const clearNotice = useCallback(() => setNotice(null), []);
  // A page can open before or after the notice for it.
  const openPage = useCallback(
    (page) => setNotice((current) => (current?.page === page ? current : null)),
    [],
  );
  // Runs one user action. A failure shows in the notice banner and returns undefined.
  const act = useCallback(async (action, { success = "" } = {}) => {
    try {
      const result = await action();
      if (success) {
        setNotice({ kind: "success", text: success });
      }
      return result;
    } catch (error) {
      setNotice({ kind: "error", text: errorMessage(error) });
      return undefined;
    }
  }, []);

  const value = useMemo(
    () => ({
      notice,
      act,
      showError,
      showSuccess,
      clearNotice,
      openPage,
      confirm: (options) => ask("confirm", options),
      prompt: (options, defaultValue) => ask("prompt", options, defaultValue),
    }),
    [notice, act, showError, showSuccess, clearNotice, openPage, ask],
  );

  function finish(result) {
    request?.resolve(result);
    setRequest(null);
  }

  return (
    <FeedbackContext.Provider value={value}>
      {children}
      {request ? <FeedbackDialog request={request} onFinish={finish} /> : null}
    </FeedbackContext.Provider>
  );
}

export function useFeedback() {
  const value = useContext(FeedbackContext);
  if (!value) {
    throw new Error("useFeedback must be used inside FeedbackProvider");
  }
  return value;
}

function FeedbackDialog({ request, onFinish }) {
  const dialogRef = useRef(null);
  const [text, setText] = useState(request.defaultValue || "");
  const isPrompt = request.type === "prompt";
  const cancelValue = isPrompt ? null : false;

  useEffect(() => {
    const dialog = dialogRef.current;
    if (dialog && !dialog.open) {
      dialog.showModal();
    }
    return () => {
      if (dialog?.open) {
        dialog.close();
      }
    };
  }, []);

  function submit(event) {
    event.preventDefault();
    onFinish(isPrompt ? text : true);
  }

  return (
    <dialog
      ref={dialogRef}
      className="modal-card feedback-dialog"
      aria-labelledby="feedback-dialog-title"
      aria-describedby={request.message && request.title ? "feedback-dialog-message" : undefined}
      onCancel={(event) => {
        event.preventDefault();
        onFinish(cancelValue);
      }}
    >
      <form onSubmit={submit}>
        <h2 id="feedback-dialog-title">{request.title || (isPrompt ? request.message : "Confirm action")}</h2>
        {request.message && (request.title || !isPrompt) ? (
          <p id="feedback-dialog-message" className="feedback-dialog-message">
            {request.message}
          </p>
        ) : null}
        {isPrompt ? (
          <label className="field-label">
            <span>{request.label || request.message || "Value"}</span>
            <input
              className="text-input"
              value={text}
              autoFocus
              spellCheck="false"
              onChange={(event) => setText(event.target.value)}
            />
          </label>
        ) : null}
        <div className="toolbar">
          <button className="ghost-button" type="button" onClick={() => onFinish(cancelValue)}>
            {request.cancelLabel || "Cancel"}
          </button>
          <button
            className={`ghost-button ${request.danger ? "danger-button" : ""}`}
            type="submit"
            autoFocus={!isPrompt}
            disabled={isPrompt && !text.trim()}
          >
            {request.confirmLabel || (isPrompt ? "Save" : "Confirm")}
          </button>
        </div>
      </form>
    </dialog>
  );
}

// Shows the current notice above the page content.
export function NoticeBanner() {
  const { notice, clearNotice } = useFeedback();
  useEffect(() => {
    if (notice?.kind !== "success") {
      return undefined;
    }
    const timer = window.setTimeout(clearNotice, 5000);
    return () => window.clearTimeout(timer);
  }, [notice, clearNotice]);
  if (!notice) {
    return null;
  }
  return (
    <div
      className={`${notice.kind === "error" ? "error-banner" : "success-banner"} notice-banner`}
      role={notice.kind === "error" ? "alert" : "status"}
    >
      <span>{notice.text}</span>
      <button className="ghost-button compact-button" type="button" onClick={clearNotice}>
        Dismiss
      </button>
    </div>
  );
}
