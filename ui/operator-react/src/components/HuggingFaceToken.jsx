import { useOperator } from "../app/OperatorContext.jsx";

// Hugging Face read token status and form. Settings and Add model use it.
export function HuggingFaceToken({ headingLevel = 3 }) {
  const {
    huggingFaceAuth,
    huggingFaceBusy,
    huggingFaceError,
    huggingFaceToken,
    saveHuggingFaceAuth,
    setHuggingFaceError,
    setHuggingFaceToken,
  } = useOperator();
  const Heading = `h${headingLevel}`;
  return (
    <>
      <Heading>Hugging Face</Heading>
      <div className="page-copy">
        Connect a Hugging Face account to import gated models into NAIM Model
        Library. NAIM places each import on an available storage node and sends
        the model to an execution node when needed.
      </div>
      <div className="subpanel">
        <div className="list-detail" role="status">
          {huggingFaceAuth.connected
            ? `Connected as ${huggingFaceAuth.username}`
            : "No Hugging Face account connected"}
        </div>
        <form className="auth-form" onSubmit={saveHuggingFaceAuth}>
          <label className="field-label" htmlFor="hf-access-token">
            Hugging Face read token
          </label>
          <div className="list-detail" id="hf-token-help">
            Create a read token in{" "}
            <a
              href="https://huggingface.co/settings/tokens"
              target="_blank"
              rel="noopener noreferrer"
            >
              Hugging Face settings
            </a>
            . Accept a model’s access terms on its Hugging Face page before
            importing it.
          </div>
          <input
            id="hf-access-token"
            className="text-input"
            type="password"
            value={huggingFaceToken}
            onChange={(event) => {
              setHuggingFaceToken(event.target.value);
              setHuggingFaceError("");
            }}
            autoComplete="off"
            spellCheck="false"
            aria-invalid={huggingFaceError ? "true" : undefined}
            aria-describedby={huggingFaceError ? "hf-token-help hf-token-error" : "hf-token-help"}
          />
          {huggingFaceError ? (
            <div id="hf-token-error" className="error-banner" role="alert">
              {huggingFaceError}
            </div>
          ) : null}
          <div className="toolbar">
            <button className="ghost-button" type="submit" disabled={huggingFaceBusy}>
              {huggingFaceBusy ? "Connecting…" : huggingFaceAuth.connected ? "Replace token" : "Connect account"}
            </button>
          </div>
        </form>
      </div>
    </>
  );
}
