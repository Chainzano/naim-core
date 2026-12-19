import { useState } from "react";
import { getDefaultRegistry } from "@rjsf/core";
import { ADDITIONAL_PROPERTY_FLAG, ariaDescribedByIds } from "@rjsf/utils";
import { CHAT_LANGUAGE_OPTIONS } from "../app/constants.js";
import { MODEL_LIBRARY_QUANTIZATION_FILTERS } from "../modelLibrary.js";
import { findHost, hostConnected, hostGpuCount, hostName, hostRoles } from "./controls.jsx";
import { buildHostNodeOptions } from "./formHelpers.js";
import { DERIVED_NAMES } from "./planeState.js";

// The widgets of the plane form. A field without a value shows the default
// of the schema; the form does not write it into the plane.

const DefaultInput = getDefaultRegistry().templates.BaseInputTemplate;

function defaultText(schema) {
  return schema.default === undefined || schema.default === "" ? "" : `Default: ${schema.default}`;
}

function inputClass(rawErrors) {
  return rawErrors?.length > 0 ? "text-input is-invalid" : "text-input";
}

export function BaseInputTemplate(props) {
  if ("const" in props.schema) {
    return <Choice {...props} choices={asChoices([props.schema.const])} />;
  }
  return (
    <DefaultInput
      {...props}
      className={inputClass(props.rawErrors)}
      placeholder={props.placeholder || defaultText(props.schema)}
      aria-invalid={props.rawErrors?.length > 0 || undefined}
    />
  );
}

function TextareaWidget({ id, value, onChange, options, schema, rawErrors }) {
  return (
    <textarea
      id={id}
      className={`editor-textarea plane-form-textarea${rawErrors?.length > 0 ? " is-invalid" : ""}`}
      rows={options.rows}
      value={value ?? ""}
      placeholder={defaultText(schema)}
      aria-invalid={rawErrors?.length > 0 || undefined}
      aria-describedby={ariaDescribedByIds(id)}
      onChange={(event) => onChange(event.target.value || undefined)}
    />
  );
}

// A list of values. The first option is "no value": the default of the schema.
// An entry of a map always has a value. Its button removes it.
function Choice({ id, value, onChange, choices, schema, rawErrors, empty }) {
  const items = choices.some((choice) => choice.value === value) || value === undefined || value === null
    ? choices
    : [...choices, { value, label: String(value) }];
  const selected = items.findIndex((choice) => choice.value === value);
  return (
    <select
      id={id}
      className={inputClass(rawErrors)}
      value={selected < 0 ? "" : String(selected)}
      aria-invalid={rawErrors?.length > 0 || undefined}
      aria-describedby={ariaDescribedByIds(id)}
      onChange={(event) => onChange(event.target.value === "" ? undefined : items[Number(event.target.value)].value)}
    >
      {selected >= 0 && ADDITIONAL_PROPERTY_FLAG in schema ? null : <option value="">{empty || defaultText(schema) || "Not set"}</option>}
      {items.map((choice, index) => (
        <option key={String(choice.value)} value={String(index)}>{choice.label}</option>
      ))}
    </select>
  );
}

const asChoices = (values) => values.map((value) => ({ value, label: String(value) }));

function SelectWidget(props) {
  const choices = (props.options.enumOptions || []).filter(({ value }) => value !== "" && value !== null);
  return <Choice {...props} choices={choices} />;
}

// The schema permits other texts here, and it names the usual ones.
function Examples(props) {
  return <Choice {...props} choices={asChoices(props.schema.examples || [])} />;
}

function Quantization(props) {
  return <Choice {...props} choices={asChoices(MODEL_LIBRARY_QUANTIZATION_FILTERS)} />;
}

function Language(props) {
  return <Choice {...props} choices={CHAT_LANGUAGE_OPTIONS} />;
}

function ResponseSkill(props) {
  const { plane, skills } = props.registry.formContext;
  const choices = (plane.skills?.factory_skill_ids || []).map((id) => ({
    value: id,
    label: skills.find((item) => item.id === id)?.name || id,
  }));
  return <Choice {...props} choices={choices} empty="Select one of the Skills of the plane" />;
}

// An agent of a role needs a role with a fixed number of agents.
function OfficeRole(props) {
  const roles = props.registry.formContext.plane.office?.roles || [];
  return <Choice {...props} choices={asChoices(roles.filter((role) => role?.name && role.agents).map((role) => role.name))} empty="Universal" />;
}

const ON_OFF = [{ value: true, label: "On" }, { value: false, label: "Off" }];

function CheckboxWidget(props) {
  const { id, label, value, onChange, schema, rawErrors, disabled } = props;
  // Without a default the controller decides, so "not set" is a choice too.
  if (!("default" in schema)) {
    return <Choice {...props} choices={ON_OFF} />;
  }
  return (
    <label className="plane-checkbox plane-check" htmlFor={id}>
      <input
        id={id}
        type="checkbox"
        checked={Boolean(value ?? schema.default)}
        disabled={disabled}
        aria-invalid={rawErrors?.length > 0 || undefined}
        aria-describedby={ariaDescribedByIds(id)}
        onChange={(event) => onChange(event.target.checked)}
      />
      <span>{label}</span>
    </label>
  );
}

// A text with suggestions from the fleet.
function Suggestions({ id, value, onChange, rawErrors, schema, children }) {
  return (
    <>
      <input
        id={id}
        className={inputClass(rawErrors)}
        list={`${id}-options`}
        value={value ?? ""}
        placeholder={defaultText(schema)}
        aria-invalid={rawErrors?.length > 0 || undefined}
        aria-describedby={ariaDescribedByIds(id)}
        onChange={(event) => onChange(event.target.value || undefined)}
      />
      <datalist id={`${id}-options`}>{children}</datalist>
    </>
  );
}

function NodeName(props) {
  return (
    <Suggestions {...props}>
      {buildHostNodeOptions(props.registry.formContext.hosts).map((host) => (
        <option key={hostName(host)} value={hostName(host)}>
          {hostConnected(host) ? "connected" : "seen"} / {hostRoles(host).join(",") || "no roles"}
        </option>
      ))}
    </Suggestions>
  );
}

function GpuDevice(props) {
  const { hosts, plane } = props.registry.formContext;
  const host = findHost(hosts, plane.placement?.execution_node);
  return (
    <Suggestions {...props}>
      {Array.from({ length: hostGpuCount(host) }, (_, index) => <option key={index} value={String(index)} />)}
    </Suggestions>
  );
}

// A name that the editor makes from the plane name.
function DerivedName(props) {
  const { plane } = props.registry.formContext;
  const path = props.id.split("_").slice(1).join("_");
  const derived = DERIVED_NAMES.find((item) => item.path.join("_") === path)?.derive(plane.plane_name);
  return (
    <>
      <BaseInputTemplate {...props} type="text" />
      {derived && derived !== props.value ? (
        <button className="ghost-button compact-button plane-derived-name" type="button" onClick={() => props.onChange(derived)}>
          Use {derived}
        </button>
      ) : null}
    </>
  );
}

export const widgets = {
  TextareaWidget, SelectWidget, CheckboxWidget,
  Examples, Quantization, Language, ResponseSkill, OfficeRole, NodeName, GpuDevice, DerivedName,
};

export function useDraft(text) {
  const [draft, setDraft] = useState({ source: text, text });
  // A change from another place replaces the text.
  return [draft.source === text ? draft.text : text, (next, source) => setDraft({ source, text: next })];
}
