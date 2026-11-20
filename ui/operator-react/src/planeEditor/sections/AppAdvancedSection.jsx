import { FIELD_INFO } from "../constants.js";
import { AdvancedSection, FieldHint, InfoLabel } from "../controls.jsx";
import { usePlaneForm } from "../PlaneFormContext.jsx";

export function AppAdvancedSection() {
  const {
    addExtraApp,
    bindCheck,
    bindNumber,
    bindText,
    fieldError,
    fieldWarning,
    form,
    inputClassName,
    removeExtraApp,
    updateExtraApp,
  } = usePlaneForm();
  return (
    <>
      {form.appEnabled || (Array.isArray(form.extraApps) && form.extraApps.length > 0) ? (
        <AdvancedSection
          title="App advanced"
          description="Keep app storage and wiring explicit because app containers are treated as opaque user workloads."
        >
          <div className="plane-form-grid">
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.appImage}>App image</InfoLabel>
              <input
                className={inputClassName(Boolean(fieldError("App image is required when app is enabled")))}
                value={form.appImage}
                onChange={bindText("appImage")}
              />
              <FieldHint message={fieldError("App image is required when app is enabled")} />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.appStartType}>App start type</InfoLabel>
              <select
                className="text-input"
                value={form.appStartType}
                onChange={bindText("appStartType")}
              >
                <option value="script">script</option>
                <option value="command">command</option>
              </select>
            </label>
          </div>
          <div className="plane-form-grid">
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.appStartValue}>
                {form.appStartType === "script" ? "App script ref" : "App command"}
              </InfoLabel>
              <input
                className="text-input"
                value={form.appStartValue}
                onChange={bindText("appStartValue")}
              />
              <FieldHint
                message={fieldWarning("App start is empty. The app container will rely on its image default command.")}
                severity="warning"
              />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.appHostPort}>App host port</InfoLabel>
              <input
                className="text-input"
                type="number"
                min="1"
                value={form.appHostPort}
                onChange={bindNumber("appHostPort")}
              />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.appContainerPort}>App container port</InfoLabel>
              <input
                className="text-input"
                type="number"
                min="1"
                value={form.appContainerPort}
                onChange={bindNumber("appContainerPort")}
              />
            </label>
          </div>
          <div className="plane-form-grid">
            <label className="field-label plane-checkbox">
              <input
                type="checkbox"
                checked={form.appHostEnabled}
                onChange={bindCheck("appHostEnabled")}
              />
              <InfoLabel info={FIELD_INFO.appHostEnabled} className="field-label-inline">
                External app host
              </InfoLabel>
            </label>
            {form.topologyEnabled ? (
              <label className="field-label">
                <InfoLabel info={FIELD_INFO.appNode}>App node</InfoLabel>
                <input className="text-input" value={form.appNode} onChange={bindText("appNode")} />
              </label>
            ) : (
              <div className="field-label">
                <InfoLabel info={FIELD_INFO.executionNode}>App placement</InfoLabel>
                <div className="plane-form-section-copy">
                  App runs on the selected execution node by default and moves only when External app host is enabled.
                </div>
              </div>
            )}
            <label className="field-label plane-checkbox">
              <input
                type="checkbox"
                checked={form.appVolumeEnabled}
                onChange={bindCheck("appVolumeEnabled")}
              />
              <InfoLabel info={FIELD_INFO.appVolumeEnabled} className="field-label-inline">
                App volume
              </InfoLabel>
            </label>
          </div>
          {form.appHostEnabled ? (
            <>
              <div className="plane-form-grid">
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.appHostAddress}>App host address</InfoLabel>
                  <input
                    className={inputClassName(Boolean(fieldError("External app host address is required.")))}
                    value={form.appHostAddress}
                    onChange={bindText("appHostAddress")}
                  />
                  <FieldHint message={fieldError("External app host address is required.")} />
                  <FieldHint message={fieldError("External app host requires the app container to be enabled.")} />
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.appHostAuthMode}>App host auth mode</InfoLabel>
                  <select
                    className="text-input"
                    value={form.appHostAuthMode}
                    onChange={bindText("appHostAuthMode")}
                  >
                    <option value="ssh-key">ssh-key</option>
                    <option value="password">password</option>
                  </select>
                </label>
              </div>
              {form.appHostAuthMode === "password" ? (
                <div className="plane-form-grid">
                  <label className="field-label">
                    <InfoLabel info={FIELD_INFO.appHostUsername}>App host username</InfoLabel>
                    <input
                      className={inputClassName(Boolean(fieldError("External app host username and password are required together.")))}
                      value={form.appHostUsername}
                      onChange={bindText("appHostUsername")}
                    />
                  </label>
                  <label className="field-label">
                    <InfoLabel info={FIELD_INFO.appHostPassword}>App host password</InfoLabel>
                    <input
                      className={inputClassName(Boolean(fieldError("External app host username and password are required together.")))}
                      type="password"
                      value={form.appHostPassword}
                      onChange={bindText("appHostPassword")}
                    />
                    <FieldHint message={fieldError("External app host username and password are required together.")} />
                  </label>
                </div>
              ) : (
                <div className="plane-form-grid">
                  <label className="field-label">
                    <InfoLabel info={FIELD_INFO.appHostSshKeyPath}>App host SSH key path</InfoLabel>
                    <input
                      className={inputClassName(Boolean(fieldError("External app host SSH key path is required.")))}
                      value={form.appHostSshKeyPath}
                      onChange={bindText("appHostSshKeyPath")}
                    />
                    <FieldHint message={fieldError("External app host SSH key path is required.")} />
                  </label>
                </div>
              )}
            </>
          ) : null}
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.appEnv}>App env</InfoLabel>
            <textarea
              className="editor-textarea plane-form-textarea"
              value={form.appEnvText}
              onChange={bindText("appEnvText")}
            />
          </label>
          {form.appVolumeEnabled ? (
            <>
              <div className="plane-form-grid">
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.appVolumeName}>App volume name</InfoLabel>
                  <input
                    className="text-input"
                    value={form.appVolumeName}
                    onChange={bindText("appVolumeName")}
                  />
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.appVolumeType}>App volume type</InfoLabel>
                  <select
                    className="text-input"
                    value={form.appVolumeType}
                    onChange={bindText("appVolumeType")}
                  >
                    <option value="persistent">persistent</option>
                    <option value="ephemeral">ephemeral</option>
                  </select>
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.appVolumeSizeGb}>App volume size GB</InfoLabel>
                  <input
                    className="text-input"
                    type="number"
                    min="1"
                    value={form.appVolumeSizeGb}
                    onChange={bindNumber("appVolumeSizeGb")}
                  />
                </label>
              </div>
              <div className="plane-form-grid">
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.appVolumeMountPath}>App volume mount path</InfoLabel>
                  <input
                    className="text-input"
                    value={form.appVolumeMountPath}
                    onChange={bindText("appVolumeMountPath")}
                  />
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.appVolumeAccess}>App volume access</InfoLabel>
                  <select
                    className="text-input"
                    value={form.appVolumeAccess}
                    onChange={bindText("appVolumeAccess")}
                  >
                    <option value="rw">rw</option>
                    <option value="ro">ro</option>
                  </select>
                </label>
              </div>
            </>
          ) : null}

          <div className="plane-form-section-header" style={{ marginTop: 20 }}>
            <div className="section-label">Additional apps</div>
            <p className="plane-form-section-copy">
              Add extra plane-scoped app containers. External app host remains primary-app only.
            </p>
          </div>
          <div style={{ display: "flex", justifyContent: "flex-end", marginBottom: 12 }}>
            <button className="ghost-button" type="button" onClick={addExtraApp}>
              Add app
            </button>
          </div>
          {(Array.isArray(form.extraApps) ? form.extraApps : []).map((entry, index) => (
            <div key={`extra-app-${index}`} className="plane-form-section" style={{ marginTop: 12 }}>
              <div
                className="plane-form-grid plane-form-grid-extra-app-heading"
              >
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.extraAppName}>App name</InfoLabel>
                  <input
                    className="text-input"
                    value={entry.name}
                    onChange={(event) =>
                      updateExtraApp(index, { name: event.target.value })
                    }
                  />
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.appImage}>App image</InfoLabel>
                  <input
                    className="text-input"
                    value={entry.image}
                    onChange={(event) =>
                      updateExtraApp(index, { image: event.target.value })
                    }
                  />
                </label>
                <button className="ghost-button" type="button" onClick={() => removeExtraApp(index)}>
                  Remove
                </button>
              </div>
              <div className="plane-form-grid">
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.appStartType}>App start type</InfoLabel>
                  <select
                    className="text-input"
                    value={entry.startType}
                    onChange={(event) =>
                      updateExtraApp(index, { startType: event.target.value })
                    }
                  >
                    <option value="script">script</option>
                    <option value="command">command</option>
                  </select>
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.appStartValue}>
                    {entry.startType === "script" ? "App script ref" : "App command"}
                  </InfoLabel>
                  <input
                    className="text-input"
                    value={entry.startValue}
                    onChange={(event) =>
                      updateExtraApp(index, { startValue: event.target.value })
                    }
                  />
                </label>
              </div>
              <div className="plane-form-grid">
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.appHostPort}>App host port</InfoLabel>
                  <input
                    className="text-input"
                    type="number"
                    min="0"
                    value={entry.hostPort}
                    onChange={(event) =>
                      updateExtraApp(index, { hostPort: event.target.value })
                    }
                  />
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.appContainerPort}>App container port</InfoLabel>
                  <input
                    className="text-input"
                    type="number"
                    min="1"
                    value={entry.containerPort}
                    onChange={(event) =>
                      updateExtraApp(index, { containerPort: event.target.value })
                    }
                  />
                </label>
                {form.topologyEnabled ? (
                  <label className="field-label">
                    <InfoLabel info={FIELD_INFO.appNode}>App node</InfoLabel>
                    <input
                      className="text-input"
                      value={entry.node}
                      onChange={(event) =>
                        updateExtraApp(index, { node: event.target.value })
                      }
                    />
                  </label>
                ) : null}
              </div>
              <label className="field-label">
                <InfoLabel info={FIELD_INFO.appEnv}>App env</InfoLabel>
                <textarea
                  className="editor-textarea plane-form-textarea"
                  value={entry.envText}
                  onChange={(event) =>
                    updateExtraApp(index, { envText: event.target.value })
                  }
                />
              </label>
              <div className="plane-form-grid">
                <label className="field-label plane-checkbox">
                  <input
                    type="checkbox"
                    checked={Boolean(entry.volumeEnabled)}
                    onChange={(event) =>
                      updateExtraApp(index, { volumeEnabled: event.target.checked })
                    }
                  />
                  <InfoLabel info={FIELD_INFO.appVolumeEnabled} className="field-label-inline">
                    App volume
                  </InfoLabel>
                </label>
              </div>
              {entry.volumeEnabled ? (
                <div className="plane-form-grid">
                  <label className="field-label">
                    <InfoLabel info={FIELD_INFO.appVolumeName}>App volume name</InfoLabel>
                    <input
                      className="text-input"
                      value={entry.volumeName}
                      onChange={(event) =>
                        updateExtraApp(index, { volumeName: event.target.value })
                      }
                    />
                  </label>
                  <label className="field-label">
                    <InfoLabel info={FIELD_INFO.appVolumeSizeGb}>App volume size GB</InfoLabel>
                    <input
                      className="text-input"
                      type="number"
                      min="1"
                      value={entry.volumeSizeGb}
                      onChange={(event) =>
                        updateExtraApp(index, { volumeSizeGb: event.target.value })
                      }
                    />
                  </label>
                  <label className="field-label">
                    <InfoLabel info={FIELD_INFO.appVolumeMountPath}>App volume mount path</InfoLabel>
                    <input
                      className="text-input"
                      value={entry.volumeMountPath}
                      onChange={(event) =>
                        updateExtraApp(index, { volumeMountPath: event.target.value })
                      }
                    />
                  </label>
                </div>
              ) : null}
            </div>
          ))}
        </AdvancedSection>
      ) : null}
    </>
  );
}
