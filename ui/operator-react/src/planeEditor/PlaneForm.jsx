import { useEffect, useMemo, useState } from "react";
import Form from "@rjsf/core";
import validator from "@rjsf/validator-ajv8";
import { ADDITIONAL_PROPERTY_FLAG, descriptionId } from "@rjsf/utils";
import { ButtonTemplates } from "../schemaFormButtons.jsx";
import { InfoLabel } from "./controls.jsx";
import { fields, sectionTools } from "./fields.jsx";
import { errorMessages, errorSchemaOf, fieldTitle } from "./planeSchema.js";
import { withValue } from "./planeState.js";
import { isHidden, PLANE_UI_SCHEMA, schemaKey, sectionsOfStep, SINGLE_CHOICES, splitFields } from "./presentation.js";
import { BaseInputTemplate, widgets } from "./widgets.jsx";
import "./planeForm.css";

// The plane form. react-jsonschema-form makes the fields from the schema of
// the controller; the templates here put them into the layout of the editor.

// The form does not write defaults into the plane: a stored plane stays as it is.
const DEFAULT_STATE = { emptyObjectFields: "skipDefaults", arrayMinItems: { populate: "never" }, constAsDefaults: "never" };

// The server refuses a field with the schema `false`. A field with one
// permitted value shows only when the plane needs it.
function isUnused(schema, name, value) {
  const field = schema.properties?.[name];
  if (field === false || field?.maxProperties === 0) {
    return value === undefined;
  }
  return Boolean(field) && "const" in field && !schema.required?.includes(name) &&
    !SINGLE_CHOICES.includes(name) && (value === undefined || value === field.const);
}

// The field, or a message and a button for a value that is not permitted here.
function fieldContent({ name, content }, { path, $id: id }, schema, value, update) {
  if (schema.properties?.[name] !== false || value === undefined) {
    return content;
  }
  return (
    <div key={name} id={`${id}_${name}`} className="plane-field is-wide plane-form-section-actions">
      <span className="field-hint is-error">{fieldTitle(name)} is not permitted here.</span>
      <button
        className="ghost-button compact-button"
        type="button"
        onClick={() => update((current) => withValue(current, [...path, name], undefined))}
      >
        Remove {fieldTitle(name)}
      </button>
    </div>
  );
}

// A section that the operator turns on and off.
function switchState({ path, schema, formData }) {
  const field = schema.properties?.enabled;
  if (!field || !("default" in field)) {
    return null;
  }
  // A plane without the section `app` has no application.
  const absent = formData === undefined && path.join(".") === "app";
  return { on: absent ? false : Boolean(formData?.enabled ?? field.default), help: field.description };
}

function MoreSettings({ title, names, formData, invalid, children }) {
  const [open, setOpen] = useState(invalid);
  useEffect(() => {
    if (invalid) {
      setOpen(true);
    }
  }, [invalid]);
  const set = names.filter((name) => formData?.[name] !== undefined).length;
  return (
    <details className="plane-more" open={open} onToggle={(event) => setOpen(event.currentTarget.open)}>
      <summary aria-label={`${title}: more settings`}>
        More settings
        <span>{invalid ? "Check the values" : `${names.length} ${names.length === 1 ? "field" : "fields"}${set > 0 ? `, ${set} set` : ""}`}</span>
      </summary>
      <div className="plane-fields">{children}</div>
    </details>
  );
}

function PlaneObject(props) {
  const { description, errorSchema, fieldPathId, formData, properties, registry, schema, title } = props;
  const { formContext } = registry;
  const { path, $id: id } = fieldPathId;
  if (path.length === 0) {
    return <PlaneStep {...{ fieldPathId, properties, schema }} plane={formContext.plane} step={formContext.step} update={formContext.update} />;
  }
  const visible = properties
    .filter(({ name, hidden }) => !hidden && !isUnused(schema, name, formData?.[name]) &&
      !isHidden(path, name, formData?.[name], formData, formContext.plane));
  const state = switchState({ path, schema, formData });
  const invalid = errorMessages(errorSchema).length > 0;
  const names = visible.map(({ name }) => name).filter((name) => !state || name !== "enabled");
  const content = (list) => list.map((name) => fieldContent(
    visible.find((property) => property.name === name), fieldPathId, schema, formData?.[name], formContext.update,
  ));
  const [main, more] = splitFields(path, names);
  const Tools = sectionTools[schemaKey(path)];
  const Heading = path.length === 1 ? "h3" : "h4";
  const Section = path.length === 1 ? "section" : "div";
  return (
    <Section
      id={id}
      className={path.length === 1 ? "plane-section" : "plane-group"}
      role={path.length === 1 ? undefined : "group"}
      aria-labelledby={`${id}-title`}
    >
      <div className="plane-section-heading">
        <Heading id={`${id}-title`}>{title}</Heading>
        {state ? (
          <label className="plane-switch" title={state.help}>
            <input
              type="checkbox"
              role="switch"
              checked={state.on}
              aria-label={title}
              onChange={(event) => {
                const { checked } = event.target;
                formContext.update((current) => withValue(current, [...path, "enabled"], checked));
              }}
            />
            <span>{state.on ? "On" : "Off"}</span>
          </label>
        ) : null}
      </div>
      {description ? <p className="plane-form-section-copy">{description}</p> : null}
      {!state || state.on || invalid ? (
        <>
          <div className="plane-fields">
            {Tools ? <Tools context={formContext} /> : null}
            {content(main)}
          </div>
          {more.length > 0 ? (
            <MoreSettings
              title={title}
              names={more}
              formData={formData}
              invalid={more.some((name) => errorMessages(errorSchema?.[name]).length > 0)}
            >
              {content(more)}
            </MoreSettings>
          ) : null}
        </>
      ) : null}
      {schema.additionalProperties ? (
        <div className="plane-form-section-actions">
          <button className="ghost-button compact-button" type="button" onClick={props.onAddProperty} aria-label={`Add entry to ${title}`}>Add entry</button>
        </div>
      ) : null}
    </Section>
  );
}

function PlaneStep({ fieldPathId, properties, plane, schema, step, update }) {
  const contentOf = (name) => fieldContent(
    properties.find((property) => property.name === name), fieldPathId, schema, plane[name], update,
  );
  const isSection = (name) => {
    const field = schema.properties[name];
    return field === false || "$ref" in field || ["object", "array"].includes(field.type);
  };
  const names = sectionsOfStep(
    step,
    properties.map(({ name }) => name).filter((name) =>
      !isUnused(schema, name, plane[name]) && !isHidden([], name, plane[name], plane, plane)),
  );
  const single = names.filter((name) => !isSection(name));
  return (
    <div className="plane-form-builder">
      {single.length > 0 ? (
        <section className="plane-section" aria-label="Plane">
          <div className="plane-fields">{single.map(contentOf)}</div>
        </section>
      ) : null}
      {names.filter(isSection).map(contentOf)}
    </div>
  );
}

function PlaneArray({ canAdd, disabled, fieldPathId, items, onAddClick, schema, title }) {
  const id = fieldPathId.$id;
  return (
    <div className="plane-items" id={id} role="group" aria-labelledby={`${id}-title`}>
      <InfoLabel info={schema.description} id={descriptionId(fieldPathId)}>
        <span id={`${id}-title`}>{title}</span>
      </InfoLabel>
      {items}
      {canAdd ? (
        <div className="plane-form-section-actions">
          <button className="ghost-button compact-button" type="button" disabled={disabled} onClick={onAddClick} aria-label={`Add to ${title}`}>
            Add
          </button>
        </div>
      ) : null}
    </div>
  );
}

function PlaneArrayItem({ buttonsProps, children, hasToolbar, index, registry }) {
  const { RemoveButton } = registry.templates.ButtonTemplates;
  return (
    <div className="plane-items-row">
      <div>{children}</div>
      {hasToolbar && buttonsProps.hasRemove ? (
        <RemoveButton id={`${buttonsProps.fieldPathId.$id}-remove-${index}`} disabled={buttonsProps.disabled} onClick={buttonsProps.onRemoveItem} registry={registry} />
      ) : null}
    </div>
  );
}

// One row of a map, for example a GPU backend of a node.
function NamedEntry({ id, label, schema, children, disabled, onKeyRenameBlur, onRemoveProperty }) {
  if (!(ADDITIONAL_PROPERTY_FLAG in schema)) {
    return children;
  }
  return (
    <div className="plane-items-row plane-named-entry">
      <div>
        <div className="field-label">
          <label htmlFor={`${id}-key`}>Name</label>
          <input id={`${id}-key`} className="text-input" defaultValue={label} onBlur={onKeyRenameBlur} disabled={disabled} />
        </div>
        {children}
      </div>
      <ButtonTemplates.RemoveButton id={`${id}-remove`} disabled={disabled} onClick={onRemoveProperty} />
    </div>
  );
}

function PlaneField(props) {
  const { id, label, displayLabel, rawDescription, required, rawErrors, schema, uiSchema, children, errors, hidden } = props;
  if (hidden) {
    return null;
  }
  const isRow = typeof props.fieldPathId.path.at(-1) === "number";
  const custom = Boolean(uiSchema?.["ui:field"]);
  const container = custom || schema.type === "object" || schema.type === "array";
  const wide = custom || schema.type === "object" || uiSchema?.["ui:widget"] === "textarea" ||
    (schema.type === "array" && childIsObject(schema, props.registry));
  const checkbox = schema.type === "boolean" && "default" in schema;
  const hasLabel = !container && !checkbox && (displayLabel !== false || schema.type === "boolean");
  return (
    <div className={`plane-field${wide ? " is-wide" : ""}${rawErrors?.length > 0 ? " has-error" : ""}`}>
      <NamedEntry {...props}>
        {hasLabel && !isRow ? (
          <InfoLabel info={rawDescription} id={descriptionId(id)}>
            <label htmlFor={id}>{label}{required ? " *" : ""}</label>
          </InfoLabel>
        ) : null}
        {isRow && !container ? <label className="sr-only" htmlFor={id}>{label}</label> : null}
        {checkbox ? (
          <div className="field-label-title">
            {children}
            {rawDescription ? <InfoLabel info={rawDescription} id={descriptionId(id)} /> : null}
          </div>
        ) : children}
        {errors}
      </NamedEntry>
    </div>
  );
}

function childIsObject(schema, registry) {
  return registry.schemaUtils.retrieveSchema(schema.items || {}).type === "object";
}

function FieldErrors({ errors = [], fieldPathId }) {
  return errors.length === 0 ? null : (
    <ul className="field-hint is-error plane-field-errors" id={`${fieldPathId.$id}__error`}>
      {errors.map((message) => <li key={message}>{message}</li>)}
    </ul>
  );
}

const templates = {
  ArrayFieldItemTemplate: PlaneArrayItem,
  ArrayFieldTemplate: PlaneArray,
  BaseInputTemplate,
  ButtonTemplates,
  FieldErrorTemplate: FieldErrors,
  FieldTemplate: PlaneField,
  ObjectFieldTemplate: PlaneObject,
};

// The library deletes the values that a change of another field makes invalid,
// and it has no option against this. changePlane must see these values: it
// puts them aside and takes them back. The last argument is "shouldSanitize".
class KeepValuesForm extends Form {
  getStateFromProps(...args) {
    args[6] = false;
    return super.getStateFromProps(...args);
  }
}

// The page checks the plane and gives all errors, so the form itself does not check.
export function PlaneForm({ schema, plane, step, readonlyName, errors, onChange, context }) {
  const extraErrors = useMemo(() => errorSchemaOf(errors), [errors]);
  const uiSchema = useMemo(
    () => (readonlyName ? { ...PLANE_UI_SCHEMA, plane_name: { "ui:readonly": true } } : PLANE_UI_SCHEMA),
    [readonlyName],
  );
  return (
    <KeepValuesForm
      tagName="div"
      className="plane-schema-form"
      idPrefix="plane"
      schema={schema}
      uiSchema={uiSchema}
      validator={validator}
      formData={plane}
      formContext={{ ...context, plane, step, update: onChange }}
      fields={fields}
      widgets={widgets}
      templates={templates}
      noValidate
      showErrorList={false}
      extraErrors={extraErrors}
      experimental_defaultFormStateBehavior={DEFAULT_STATE}
      onChange={({ formData }) => onChange(() => formData)}
    >
      <span />
    </KeepValuesForm>
  );
}
