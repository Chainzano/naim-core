import { FIELD_INFO, TURBOQUANT_CACHE_TYPES, TURBOQUANT_DEFAULT_CACHE_TYPE_K, TURBOQUANT_DEFAULT_CACHE_TYPE_V } from "../constants.js";
import { FieldHint, InfoLabel, SectionActions, SectionMeta } from "../controls.jsx";
import { usePlaneForm } from "../PlaneFormContext.jsx";

export function FeatureDetailsSection() {
  const {
    bindCheck,
    bindNumber,
    bindText,
    fieldError,
    fieldWarning,
    filteredSecuredUsers,
    form,
    securedUserFilter,
    setKnowledgeSelectorOpen,
    setSecuredUserFilter,
    toggleSecuredConnectionUser,
  } = usePlaneForm();
  return (
    <>
      {form.securedConnectionEnabled ? (
        <div className="plane-form-toggle">
          <div className="plane-form-section-header">
            <InfoLabel info={FIELD_INFO.securedConnectionEnabled}>Secured Connection</InfoLabel>
            <p className="plane-form-section-copy">
              HTTPS/TLS is required and only selected User Storage identities can obtain SSH API sessions.
            </p>
          </div>
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.securedConnectionUserIds}>Filter users</InfoLabel>
            <input
              className="text-input"
              value={securedUserFilter}
              onChange={(event) => setSecuredUserFilter(event.target.value)}
              placeholder="Search by name, key, fingerprint, or authorization date"
            />
          </label>
          <div className="factory-skill-table-shell">
            <table className="factory-skill-table">
              <thead>
                <tr>
                  <th>Select</th>
                  <th>Name</th>
                  <th>Fingerprint</th>
                  <th>Last auth</th>
                  <th>Id</th>
                </tr>
              </thead>
              <tbody>
                {filteredSecuredUsers.length === 0 ? (
                  <tr>
                    <td colSpan="5" className="factory-skill-table-empty">
                      No User Storage records match the current filter.
                    </td>
                  </tr>
                ) : (
                  filteredSecuredUsers.map((item) => {
                    const selected = Array.isArray(form.securedConnectionUserIds)
                      ? form.securedConnectionUserIds.includes(item.id)
                      : false;
                    return (
                      <tr key={item.id}>
                        <td>
                          <input
                            type="checkbox"
                            checked={selected}
                            onChange={() => toggleSecuredConnectionUser(item.id)}
                          />
                        </td>
                        <td>{item.name || "unnamed-user"}</td>
                        <td className="factory-skill-table-id">{item.fingerprint || "none"}</td>
                        <td>{item.last_authorized_at || "never"}</td>
                        <td className="factory-skill-table-id">{item.id}</td>
                      </tr>
                    );
                  })
                )}
              </tbody>
            </table>
          </div>
          <FieldHint message={fieldError("Secured Connection requires at least one selected User Storage user.")} />
        </div>
      ) : null}
      {form.planeMode === "llm" && form.knowledgeEnabled ? (
        <div className="plane-form-toggle">
          <div className="plane-form-section-header">
            <InfoLabel info={FIELD_INFO.knowledgeEnabled}>Knowledge Base</InfoLabel>
            <p className="plane-form-section-copy">
              Selected canonical knowledge records are attached by latest knowledge id.
            </p>
          </div>
          <SectionActions>
            <button
              className="ghost-button"
              type="button"
              onClick={() => setKnowledgeSelectorOpen(true)}
            >
              Select knowledge
            </button>
          </SectionActions>
          <SectionMeta>
            {(Array.isArray(form.selectedKnowledgeIds) ? form.selectedKnowledgeIds.length : 0)} selected
          </SectionMeta>
        </div>
      ) : null}
      {form.planeMode === "llm" && form.browsingEnabled ? (
        <div className="plane-form-toggle">
          <div className="plane-form-section-header">
            <InfoLabel info={FIELD_INFO.browsingEnabled}>Isolated Browsing</InfoLabel>
            <p className="plane-form-section-copy">
              Search and sanitized fetch are enabled. Browser sessions stay approval-gated until
              explicitly allowed below.
            </p>
          </div>
          <label className="field-label plane-checkbox">
            <input
              type="checkbox"
              checked={form.browserSessionEnabled}
              onChange={bindCheck("browserSessionEnabled")}
            />
            <InfoLabel info={FIELD_INFO.browserSessionEnabled} className="field-label-inline">
              Enable browser sessions
            </InfoLabel>
          </label>
          <FieldHint
            message={fieldWarning("Browser sessions are ignored until Isolated Browsing is enabled.")}
            severity="warning"
          />
          <div className="plane-form-grid">
            <label className="field-label plane-checkbox">
              <input
                type="checkbox"
                checked={form.renderedBrowserEnabled}
                onChange={bindCheck("renderedBrowserEnabled")}
              />
              <InfoLabel info={FIELD_INFO.renderedBrowserEnabled} className="field-label-inline">
                Enable rendered browser
              </InfoLabel>
            </label>
            <label className="field-label plane-checkbox">
              <input
                type="checkbox"
                checked={form.browsingLoginEnabled}
                onChange={bindCheck("browsingLoginEnabled")}
              />
              <InfoLabel info={FIELD_INFO.browsingLoginEnabled} className="field-label-inline">
                Enable login sessions
              </InfoLabel>
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.browsingMaxSearchResults}>Max search results</InfoLabel>
              <input
                className="text-input"
                type="number"
                min="1"
                value={form.browsingMaxSearchResults}
                onChange={bindNumber("browsingMaxSearchResults")}
              />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.browsingMaxFetchBytes}>Max fetch bytes</InfoLabel>
              <input
                className="text-input"
                type="number"
                min="1"
                value={form.browsingMaxFetchBytes}
                onChange={bindNumber("browsingMaxFetchBytes")}
              />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.browsingMaxBrowserSessions}>Max browser sessions</InfoLabel>
              <input
                className="text-input"
                type="number"
                min="1"
                max="256"
                value={form.browsingMaxBrowserSessions}
                onChange={bindNumber("browsingMaxBrowserSessions")}
              />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.browsingSessionIdleTimeoutSeconds}>Session idle timeout, seconds</InfoLabel>
              <input
                className="text-input"
                type="number"
                min="30"
                max="86400"
                value={form.browsingSessionIdleTimeoutSeconds}
                onChange={bindNumber("browsingSessionIdleTimeoutSeconds")}
              />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.webgatewayImage}>WebGateway image</InfoLabel>
              <input
                className="text-input"
                value={form.webgatewayImage}
                onChange={bindText("webgatewayImage")}
              />
            </label>
          </div>
        </div>
      ) : null}
      {form.planeMode === "llm" && form.turboquantEnabled ? (
        <div className="plane-form-toggle">
          <div className="plane-form-section-header">
            <InfoLabel info={FIELD_INFO.turboquantEnabled}>TurboQuant</InfoLabel>
            <p className="plane-form-section-copy">
              KV-cache quantization for the llama.cpp serving path. Implicit defaults when enabled:
              {` ${TURBOQUANT_DEFAULT_CACHE_TYPE_K} / ${TURBOQUANT_DEFAULT_CACHE_TYPE_V}`}.
            </p>
          </div>
          <div className="plane-form-grid">
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.turboquantCacheTypeK}>K cache type</InfoLabel>
              <select
                className="text-input"
                value={form.turboquantCacheTypeK}
                onChange={bindText("turboquantCacheTypeK")}
              >
                {TURBOQUANT_CACHE_TYPES.map((item) => (
                  <option key={item} value={item}>
                    {item}
                  </option>
                ))}
              </select>
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.turboquantCacheTypeV}>V cache type</InfoLabel>
              <select
                className="text-input"
                value={form.turboquantCacheTypeV}
                onChange={bindText("turboquantCacheTypeV")}
              >
                {TURBOQUANT_CACHE_TYPES.map((item) => (
                  <option key={item} value={item}>
                    {item}
                  </option>
                ))}
              </select>
            </label>
          </div>
        </div>
      ) : null}
      {form.planeMode === "llm" && form.contextCompressionEnabled ? (
        <div className="plane-form-toggle">
          <div className="plane-form-section-header">
            <InfoLabel info={FIELD_INFO.contextCompressionEnabled}>
              Context Compression
            </InfoLabel>
            <p className="plane-form-section-copy">
              Controller-side prompt compaction for dialog history and Knowledge Base context
              before the request reaches infer.
            </p>
          </div>
          <div className="plane-form-grid">
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.contextCompressionMode}>Mode</InfoLabel>
              <input
                className="text-input"
                value={form.contextCompressionMode}
                onChange={bindText("contextCompressionMode")}
                readOnly
              />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.contextCompressionTarget}>Target</InfoLabel>
              <input
                className="text-input"
                value={form.contextCompressionTarget}
                onChange={bindText("contextCompressionTarget")}
                readOnly
              />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.contextCompressionMemoryPriority}>
                Memory priority
              </InfoLabel>
              <input
                className="text-input"
                value={form.contextCompressionMemoryPriority}
                onChange={bindText("contextCompressionMemoryPriority")}
                readOnly
              />
            </label>
          </div>
        </div>
      ) : null}
      {form.planeMode === "llm" && form.toolDisclosureEnabled ? (
        <div className="plane-form-toggle">
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.toolDisclosureMinimumSchemaBytes}>
              Tool schema threshold (bytes)
            </InfoLabel>
            <input
              className="text-input"
              type="number"
              min="1024"
              max="1048576"
              value={form.toolDisclosureMinimumSchemaBytes}
              onChange={bindText("toolDisclosureMinimumSchemaBytes")}
            />
          </label>
        </div>
      ) : null}
    </>
  );
}
