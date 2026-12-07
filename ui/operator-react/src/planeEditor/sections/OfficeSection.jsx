import { FIELD_INFO } from "../constants.js";
import { FieldHint, InfoLabel, SectionHeader, updatePlaneDialogForm } from "../controls.jsx";
import { OFFICE_AGENT_TEXT_LIMIT, OFFICE_MAX_AGENT_ENTRIES, OFFICE_MAX_ROLES, newOfficeAgent, newOfficeRole } from "../office.js";
import { usePlaneForm } from "../PlaneFormContext.jsx";

// The agent office of an LLM plane: the switch, the agent limits, the roles
// with their priority, and the agents in free text. Priority 0 is the most
// important role: the task board gives its ready tasks to agents first.
export function OfficeSection() {
  const { bindCheck, bindNumber, fieldError, form, setDialog } = usePlaneForm();
  if (form.planeMode !== "llm") {
    return null;
  }
  const roles = Array.isArray(form.officeRoles) ? form.officeRoles : [];
  const limitError = fieldError("Office max agents", "Office active workers");
  const roleError = fieldError("Office role", "Office roles");
  const agents = Array.isArray(form.officeAgents) ? form.officeAgents : [];
  const agentError = fieldError("Office agent", "Office agents");
  const fixedRoles = roles.filter((role) => String(role.agents ?? "").trim() && String(role.name || "").trim());

  function setRoles(update) {
    updatePlaneDialogForm(setDialog, (current) => ({
      ...current,
      officeRoles: update(Array.isArray(current.officeRoles) ? current.officeRoles : []),
    }));
  }
  function updateRole(index, field, value) {
    setRoles((current) =>
      current.map((role, position) => (position === index ? { ...role, [field]: value } : role)),
    );
  }
  function setAgents(update) {
    updatePlaneDialogForm(setDialog, (current) => ({
      ...current,
      officeAgents: update(Array.isArray(current.officeAgents) ? current.officeAgents : []),
    }));
  }
  function updateAgent(index, field, value) {
    setAgents((current) =>
      current.map((agent, position) => (position === index ? { ...agent, [field]: value } : agent)),
    );
  }

  return (
    <>
      <SectionHeader
        title="Agent office"
        description="Agents of the plane take tasks from one task board. Roles with a lower priority number get free agents first: 0 is the most important."
      />
      <div className="plane-form-grid">
        <label className="field-label plane-checkbox">
          <input type="checkbox" checked={Boolean(form.officeEnabled)} onChange={bindCheck("officeEnabled")} />
          <InfoLabel info={FIELD_INFO.officeEnabled} className="field-label-inline">
            Office
          </InfoLabel>
        </label>
        {form.officeEnabled ? (
          <>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.officeMaxAgents}>Max agents</InfoLabel>
              <input
                className={limitError ? "text-input is-invalid" : "text-input"}
                type="number"
                min="1"
                max="32"
                value={form.officeMaxAgents}
                onChange={bindNumber("officeMaxAgents")}
              />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.officeMaxActiveWorkers}>Active workers</InfoLabel>
              <input
                className={limitError ? "text-input is-invalid" : "text-input"}
                type="number"
                min="1"
                max="16"
                value={form.officeMaxActiveWorkers}
                onChange={bindNumber("officeMaxActiveWorkers")}
              />
            </label>
          </>
        ) : null}
      </div>
      <FieldHint message={limitError} severity="error" />
      {form.officeEnabled ? (
        <>
          {roles.map((role, index) => (
            <div key={`office-role-${index}`} className="plane-form-section plane-office-role">
              <div className="plane-form-grid plane-form-grid-extra-app-heading">
                <label className="field-label">
                  <span>Role name</span>
                  <input
                    className="text-input"
                    value={role.name}
                    onChange={(event) => updateRole(index, "name", event.target.value)}
                  />
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.officeRolePriority}>Priority</InfoLabel>
                  <input
                    className="text-input"
                    type="number"
                    min="0"
                    max="100"
                    value={role.priority}
                    onChange={(event) => updateRole(index, "priority", event.target.value)}
                  />
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.officeRoleAgents}>Agents</InfoLabel>
                  <input
                    className="text-input"
                    type="number"
                    min="1"
                    max="16"
                    placeholder="on demand"
                    value={role.agents ?? ""}
                    onChange={(event) => updateRole(index, "agents", event.target.value)}
                  />
                </label>
                <button
                  className="ghost-button"
                  type="button"
                  onClick={() => setRoles((current) => current.filter((_, position) => position !== index))}
                >
                  Remove
                </button>
              </div>
              <label className="field-label">
                <span>Prompt</span>
                <textarea
                  className="editor-textarea plane-form-textarea"
                  value={role.prompt}
                  onChange={(event) => updateRole(index, "prompt", event.target.value)}
                />
              </label>
              {role.tools?.length ? (
                <p className="plane-form-section-copy">Tools: {role.tools.join(", ")}</p>
              ) : null}
            </div>
          ))}
          <div className="plane-form-section-actions">
            <button
              className="ghost-button"
              type="button"
              disabled={roles.length >= OFFICE_MAX_ROLES}
              onClick={() => setRoles((current) => [...current, newOfficeRole()])}
            >
              Add role
            </button>
          </div>
          <FieldHint message={roleError} severity="error" />
          <div className="plane-office-agents-heading">
            <InfoLabel info={FIELD_INFO.officeAgents}>Agents</InfoLabel>
            <span className="plane-form-section-copy">
              {agents.filter((agent) => !String(agent.role || "").trim()).length} universal
            </span>
          </div>
          {agents.map((agent, index) => (
            <div key={`office-agent-${index}`} className="plane-form-section plane-office-agent">
              <div className="plane-form-grid plane-form-grid-extra-app-heading">
                <label className="field-label">
                  <span>Role</span>
                  <select
                    className="text-input"
                    value={agent.role || ""}
                    onChange={(event) => updateAgent(index, "role", event.target.value)}
                  >
                    <option value="">Universal</option>
                    {fixedRoles.map((role) => (
                      <option key={role.name} value={role.name}>
                        {role.name}
                      </option>
                    ))}
                    {agent.role && !fixedRoles.some((role) => role.name === agent.role) ? (
                      <option value={agent.role}>{agent.role}</option>
                    ) : null}
                  </select>
                </label>
                <button
                  className="ghost-button"
                  type="button"
                  onClick={() => setAgents((current) => current.filter((_, position) => position !== index))}
                >
                  Remove
                </button>
              </div>
              <label className="field-label">
                <span>Description</span>
                <textarea
                  className="editor-textarea plane-form-textarea"
                  maxLength={OFFICE_AGENT_TEXT_LIMIT}
                  placeholder="Mia: cheerful, short sentences, likes cats and charts, red hair, green coat."
                  value={agent.text}
                  onChange={(event) => updateAgent(index, "text", event.target.value)}
                />
              </label>
            </div>
          ))}
          <div className="plane-form-section-actions">
            <button
              className="ghost-button"
              type="button"
              disabled={agents.length >= OFFICE_MAX_AGENT_ENTRIES}
              onClick={() => setAgents((current) => [...current, newOfficeAgent()])}
            >
              Add agent
            </button>
          </div>
          <FieldHint message={agentError} severity="error" />
        </>
      ) : null}
    </>
  );
}
