import { useState } from "react";
import { ariaDescribedByIds } from "@rjsf/utils";
import { KnowledgeBaseSelectorModal } from "../KnowledgeBaseSelectorModal.jsx";
import { buildSkillsFactoryGroupTree, collectGroupSkillIds, collectSkillsFactoryTreePaths, filterPlaneSelectableSkills, formatSkillGroupPath, skillAvailability, skillPlaneNames } from "../skillsFactory.js";
import { PROGRAM_BINDING_EFFECTS } from "../app/planeView.js";
import { FieldHint, InfoLabel, ModelLibraryPicker } from "./controls.jsx";
import { chooseDefaultPlaneNode, filterUserStorageItems, isTtsModelLibraryItem, isWhisperModelLibraryItem, parseEnvText, renderEnvText } from "./formHelpers.js";
import { PlaneModels } from "./PlaneModels.jsx";
import { isPlainObject } from "./formPatch.js";
import { errorMessages } from "./planeSchema.js";
import { addApplication, applyLibraryModel, applyVoiceModel } from "./planeState.js";
import { useDraft } from "./widgets.jsx";

// The controls that need data of the fleet or of other pages.

function FieldHeading({ schema, htmlFor }) {
  return (
    <InfoLabel info={schema.description} id={htmlFor && `${htmlFor}__description`}>
      {htmlFor ? <label htmlFor={htmlFor}>{schema.title}</label> : schema.title}
    </InfoLabel>
  );
}

function Environment({ schema, errorSchema, rawErrors = [], formData = {}, fieldPathId, onChange }) {
  const id = fieldPathId.$id;
  // The text has one variable in each line, so it cannot show such a value.
  const multiline = Object.entries(formData).filter(([, value]) => String(value).includes("\n"));
  const lines = Object.entries(formData).filter((entry) => !multiline.some(([name]) => name === entry[0]));
  const [text, setText] = useDraft(renderEnvText(Object.fromEntries(lines)));
  const entryErrors = Object.entries(errorSchema || {})
    .flatMap(([name, errors]) => errorMessages(errors).map((message) => `${name}: ${message}`));
  return (
    <div className="plane-field-body">
      <FieldHeading schema={schema} htmlFor={id} />
      <textarea
        id={id}
        className="editor-textarea plane-form-textarea"
        value={text}
        placeholder="NAME=value"
        spellCheck="false"
        aria-invalid={rawErrors.length + entryErrors.length > 0 || undefined}
        aria-describedby={ariaDescribedByIds(id)}
        onChange={(event) => {
          const next = parseEnvText(event.target.value);
          const all = { ...next, ...Object.fromEntries(multiline) };
          setText(event.target.value, renderEnvText(next));
          onChange(Object.keys(all).length > 0 ? all : undefined, fieldPathId.path);
        }}
      />
      {entryErrors.map((message) => <FieldHint key={message} message={message} />)}
      {multiline.length > 0 ? (
        <p className="plane-form-section-copy">
          Not shown, because the value has more than one line: {multiline.map(([name]) => name).join(", ")}. A save keeps it.
        </p>
      ) : null}
    </div>
  );
}

// An object with fields that the schema does not name.
function JsonObject({ schema, formData, fieldPathId, onChange }) {
  const id = fieldPathId.$id;
  const render = (value) => (value === undefined ? "" : JSON.stringify(value, null, 2));
  const [text, setText] = useDraft(render(formData));
  const [error, setError] = useState("");
  return (
    <div className="plane-field-body">
      <FieldHeading schema={schema} htmlFor={id} />
      <textarea
        id={id}
        className="editor-textarea plane-form-textarea"
        value={text}
        placeholder="JSON object"
        spellCheck="false"
        aria-invalid={Boolean(error) || undefined}
        aria-describedby={`${id}__json ${ariaDescribedByIds(id)}`}
        onChange={(event) => {
          const { value } = event.target;
          try {
            const next = value.trim() ? JSON.parse(value) : undefined;
            if (next !== undefined && !isPlainObject(next)) {
              throw new TypeError();
            }
            setText(value, render(next));
            setError("");
            onChange(next, fieldPathId.path);
          } catch {
            setText(value, render(formData));
            setError("This text is not a JSON object. The plane keeps the last correct value.");
          }
        }}
      />
      <FieldHint id={`${id}__json`} message={error} />
    </div>
  );
}

function toggled(ids, id) {
  return ids.includes(id) ? ids.filter((item) => item !== id) : [...ids, id];
}

// The ids that no row of the table shows, for example a removed user.
function UnknownIds({ ids, onRemove }) {
  return ids.length === 0 ? null : (
    <ul className="plane-unknown-ids">
      {ids.map((id) => (
        <li key={id}>
          <code>{id}</code> is not in the list any more.
          <button className="ghost-button compact-button" type="button" onClick={() => onRemove(id)}>Remove</button>
        </li>
      ))}
    </ul>
  );
}

function Users({ schema, formData = [], fieldPathId, onChange, registry }) {
  const [filter, setFilter] = useState("");
  const { users } = registry.formContext;
  const rows = filterUserStorageItems(users, filter);
  const toggle = (id) => onChange(toggled(formData, id), fieldPathId.path);
  return (
    <div className="plane-field-body">
      <FieldHeading schema={schema} />
      <input
        className="text-input"
        aria-label="Filter users"
        value={filter}
        onChange={(event) => setFilter(event.target.value)}
        placeholder="Search by name, key, fingerprint, or authorization date"
      />
      <div className="factory-skill-table-shell">
        <table className="factory-skill-table">
          <thead>
            <tr><th>Select</th><th>Name</th><th>Fingerprint</th><th>Last auth</th><th>ID</th></tr>
          </thead>
          <tbody>
            {rows.length === 0 ? (
              <tr><td colSpan="5" className="factory-skill-table-empty">No User Storage records match the current filter.</td></tr>
            ) : rows.map((item) => (
              <tr key={item.id}>
                <td><input type="checkbox" aria-label={`Select ${item.name || item.id}`} checked={formData.includes(item.id)} onChange={() => toggle(item.id)} /></td>
                <td>{item.name || "unnamed-user"}</td>
                <td className="factory-skill-table-id">{item.fingerprint || "none"}</td>
                <td>{item.last_authorized_at || "never"}</td>
                <td className="factory-skill-table-id">{item.id}</td>
              </tr>
            ))}
          </tbody>
        </table>
      </div>
      <UnknownIds ids={formData.filter((id) => !users.some((item) => item.id === id))} onRemove={toggle} />
    </div>
  );
}

function SkillGroup({ node, expanded, onExpand, selected, onSelect, onChoose }) {
  const open = expanded.includes(node.path || "");
  const hasChildren = node.children.length > 0;
  return (
    <div className="skills-factory-group-node">
      <div className="skills-factory-group-row">
        <button
          className={`ghost-button compact-button skills-factory-group-toggle ${open ? "is-expanded" : ""}`}
          type="button"
          disabled={!hasChildren}
          onClick={() => onExpand(toggled(expanded, node.path || ""))}
          aria-label={open ? `Collapse ${node.label}` : `Expand ${node.label}`}
        >
          <span className="skills-factory-group-toggle-glyph">{hasChildren ? "▾" : "•"}</span>
        </button>
        <button
          className={`ghost-button skills-factory-group-button ${selected === node.path ? "is-active" : ""}`}
          type="button"
          onClick={() => onSelect(node.path)}
        >
          <span className="skills-factory-group-copy">
            <span>{node.label}</span>
            {node.direct_skill_count > 0 ? <span className="skills-factory-group-meta">{node.direct_skill_count} direct</span> : null}
          </span>
          <span className="tag">{node.total_skill_count}</span>
        </button>
        {node.path ? (
          <div className="plane-form-section-actions">
            <button className="ghost-button compact-button" type="button" onClick={() => onChoose(node.path, true)}>Select group</button>
            <button className="ghost-button compact-button" type="button" onClick={() => onChoose(node.path, false)}>Clear group</button>
          </div>
        ) : null}
      </div>
      {hasChildren && open ? (
        <div className="skills-factory-group-children">
          {node.children.map((child) => (
            <SkillGroup key={child.path} {...{ node: child, expanded, onExpand, selected, onSelect, onChoose }} />
          ))}
        </div>
      ) : null}
    </div>
  );
}

function FactorySkills({ schema, formData = [], fieldPathId, onChange, registry }) {
  const { skills, skillGroups } = registry.formContext;
  const [filter, setFilter] = useState("");
  const [group, setGroup] = useState("");
  const [expanded, setExpanded] = useState([""]);
  const tree = buildSkillsFactoryGroupTree(skills, skillGroups);
  const rows = filterPlaneSelectableSkills(skills, filter, group);
  const change = (ids) => onChange(ids, fieldPathId.path);
  const chooseGroup = (path, on) => {
    const ids = collectGroupSkillIds(skills, path);
    const others = formData.filter((id) => !ids.includes(id));
    change(on ? [...others, ...ids] : others);
  };
  return (
    <div className="plane-field-body">
      <FieldHeading schema={schema} />
      <p className="plane-form-section-copy">{formData.length} selected</p>
      <input
        className="text-input"
        aria-label="Filter Skills"
        value={filter}
        onChange={(event) => setFilter(event.target.value)}
        placeholder="Search by id, name, kind, status, usage, or plane"
      />
      <div className="skills-factory-selector-layout">
        <div className="skills-factory-group-shell">
          <span className="field-label-title">Groups</span>
          <div className="toolbar">
            <button className="ghost-button compact-button" type="button" disabled={!group} onClick={() => setGroup("")}>Show all</button>
            <button className="ghost-button compact-button" type="button" onClick={() => setExpanded(collectSkillsFactoryTreePaths(tree))}>Expand all</button>
            <button className="ghost-button compact-button" type="button" onClick={() => setExpanded([""])}>Collapse tree</button>
          </div>
          <div className="skills-factory-group-tree">
            <SkillGroup node={tree} expanded={expanded} onExpand={setExpanded} selected={group} onSelect={setGroup} onChoose={chooseGroup} />
          </div>
        </div>
        <div className="factory-skill-table-shell">
          <table className="factory-skill-table">
            <thead>
              <tr><th>Select</th><th>Group</th><th>Name</th><th>ID</th><th>Kind</th><th>Version</th><th>Planes</th></tr>
            </thead>
            <tbody>
              {rows.length === 0 ? (
                <tr><td colSpan="7" className="factory-skill-table-empty">No Skills Factory skills match the current filter.</td></tr>
              ) : rows.map((item) => {
                const availability = skillAvailability(item);
                return (
                  <tr key={item.id}>
                    <td><input type="checkbox" aria-label={`Attach ${item.id}`} checked={formData.includes(item.id)} onChange={() => change(toggled(formData, item.id))} /></td>
                    <td>{formatSkillGroupPath(item.group_path)}</td>
                    <td>{item.name || "unnamed-skill"}</td>
                    <td className="factory-skill-table-id">{item.id}</td>
                    <td>{item.kind || "none"}</td>
                    <td><span className={`tag ${availability.className}`} title={item.blocked_reason || undefined}>{availability.label}</span></td>
                    <td>{skillPlaneNames(item).length}</td>
                  </tr>
                );
              })}
            </tbody>
          </table>
        </div>
      </div>
      <UnknownIds ids={formData.filter((id) => !skills.some((item) => item.id === id))} onRemove={(id) => change(toggled(formData, id))} />
    </div>
  );
}

function KnowledgeRecords({ schema, formData = [], fieldPathId, onChange }) {
  const [open, setOpen] = useState(false);
  const change = (ids) => onChange(ids, fieldPathId.path);
  return (
    <div className="plane-field-body">
      <FieldHeading schema={schema} />
      <div className="plane-form-section-actions">
        <button className="ghost-button" type="button" onClick={() => setOpen(true)}>Select knowledge</button>
        <span className="plane-form-section-copy">{formData.length} selected</span>
      </div>
      <KnowledgeBaseSelectorModal
        open={open}
        selectedKnowledgeIds={formData}
        onClose={() => setOpen(false)}
        onToggleKnowledge={(id) => id && change(toggled(formData, id))}
        onSelectAll={(ids) => change([...new Set([...formData, ...ids.filter(Boolean)])])}
        onUnselectAll={(ids) => change(formData.filter((id) => !ids.includes(id)))}
      />
    </div>
  );
}

function Effects({ schema, formData, fieldPathId, onChange }) {
  const selected = formData ?? schema.default ?? [];
  return (
    <div className="plane-field-body" role="group" aria-label={schema.title}>
      <FieldHeading schema={schema} />
      <div className="skill-effects-grid">
        {PROGRAM_BINDING_EFFECTS.map((effect) => (
          <label className="node-service-checkbox" key={effect.value}>
            <input
              type="checkbox"
              checked={selected.includes(effect.value)}
              onChange={(event) => onChange(
                PROGRAM_BINDING_EFFECTS.map((item) => item.value).filter((item) =>
                  item === effect.value ? event.target.checked : selected.includes(item)),
                fieldPathId.path,
              )}
            />
            <span>
              <strong>{effect.label}</strong>
              <small>{effect.detail}</small>
            </span>
          </label>
        ))}
      </div>
    </div>
  );
}

export const fields = { Effects, Environment, JsonObject, Users, FactorySkills, KnowledgeRecords, PlaneModels };

function PlaneModelPicker({ context }) {
  const { library, plane, update } = context;
  if (!["library", "local"].includes(plane.model?.source?.type)) {
    return null;
  }
  return (
    <LibraryModels
      items={library}
      path={plane.model?.source?.path}
      onSelect={(item) => update((current) => applyLibraryModel(current, item))}
      title="Model Library"
      info="Select a model. The form then sets its source and how the node gets its files."
    />
  );
}

function LibraryModels({ items, path, onSelect, title, info }) {
  return (
    <div className="plane-field-body plane-field is-wide">
      <InfoLabel info={info}>{title}</InfoLabel>
      <ModelLibraryPicker items={items} selectedPath={path} onSelect={onSelect} />
    </div>
  );
}

function voicePicker(feature, matches, title) {
  return function VoiceModelPicker({ context }) {
    const { library, plane, update } = context;
    return (
      <LibraryModels
        items={library.filter(matches)}
        path={plane.features?.[feature]?.model?.source?.path}
        onSelect={(item) => update((current) => applyVoiceModel(current, feature, item))}
        title={title}
        info="Select a model. The form then sets its source, its path in the container and a part of the GPU."
      />
    );
  };
}

function PlacementTools({ context }) {
  const { hosts, plane, update } = context;
  const { execution_node: node, worker_nodes: workers = [], services = {} } = plane.placement || {};
  const others = [
    ...Object.entries(services).map(([service, name]) => `${service} on ${name}`),
    ...(workers.filter(Boolean).length > 0 ? [`workers on ${workers.filter(Boolean).join(", ")}`] : []),
  ];
  return (
    <div className="plane-form-section-actions plane-field is-wide">
      <p className="plane-form-section-copy">
        {others.length > 0 ? `Services on ${node}; ${others.join("; ")}.` : `All services and workers on ${node || "no node"}.`}
      </p>
      <button
        className="ghost-button compact-button"
        type="button"
        onClick={() => update((current) => {
          const { worker_nodes: _workers, ...placement } = current.placement || {};
          return { ...current, placement: { ...placement, execution_node: chooseDefaultPlaneNode(hosts, "execution") } };
        })}
      >
        Use one node
      </button>
    </div>
  );
}

function AddApplication({ context }) {
  return (
    <div className="plane-form-section-actions plane-field is-wide">
      <button className="ghost-button compact-button" type="button" onClick={() => context.update(addApplication)}>
        Add another application
      </button>
    </div>
  );
}

// Controls at the top of a section, by the path in the schema.
export const sectionTools = {
  model: PlaneModelPicker,
  placement: PlacementTools,
  app: AddApplication,
  "features.voice_listener.model": voicePicker("voice_listener", isWhisperModelLibraryItem, "Whisper Model Library"),
  "features.voice_maker.model": voicePicker("voice_maker", isTtsModelLibraryItem, "TTS Model Library"),
};
