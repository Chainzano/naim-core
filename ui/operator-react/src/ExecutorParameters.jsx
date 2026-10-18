import React from "react";
import Form, { getDefaultRegistry } from "@rjsf/core";
import validator from "@rjsf/validator-ajv8";
import { ADDITIONAL_PROPERTY_FLAG, getDefaultFormState, getTemplate, getUiOptions, orderProperties } from "@rjsf/utils";
import { WorkflowFieldType } from "./WorkflowTypes.jsx";
import TrainingStorageSource from "./TrainingStorageSource.jsx";
import { TrainingCredentialSelect } from "./TrainingCredentials.jsx";

const defaultFormStateBehavior = { arrayMinItems: { populate: "requiredOnly" }, constAsDefaults: "skipOneOf" };

export function parameterDefaults(schema) {
  const declared = Object.fromEntries(Object.entries(schema.properties || {}).filter(([, field]) => "default" in field)
    .map(([key, field]) => [key, structuredClone(field.default)]));
  return getDefaultFormState(validator, schema, declared, undefined, false, defaultFormStateBehavior);
}

function action(label, path) {
  return function SchemaAction({ id, className = "", onClick, disabled, style }) {
    return <button id={id} className={`wf-schema-action ${className}`} type="button" title={label} aria-label={label} disabled={disabled} onClick={onClick} style={style}>
      <svg width="20" height="20" viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth="1.5" strokeLinecap="round" strokeLinejoin="round" aria-hidden="true"><path d={path} /></svg>
    </button>;
  };
}
const ButtonTemplates = {
  AddButton: action("Add", "M12 5v14M5 12h14"), RemoveButton: action("Remove", "M5 12h14"),
  MoveUpButton: action("Move up", "m6 14 6-6 6 6"), MoveDownButton: action("Move down", "m6 10 6 6 6-6"),
  CopyButton: action("Copy", "M9 9h11v11H9zM4 15V4h11"), ClearButton: action("Clear", "m6 6 12 12M6 18 18 6"),
};
const DefaultObjectFieldTemplate = getDefaultRegistry().templates.ObjectFieldTemplate;

function fieldErrors(value) {
  if (!value || typeof value !== "object") return false;
  return Boolean(value.__errors?.length) || Object.values(value).some(fieldErrors);
}

function ObjectParameters(props) {
  const order = props.schema["x-naim-order"];
  const properties = Array.isArray(order)
    ? orderProperties(props.properties.map(property => property.name), order).map(name => props.properties.find(property => property.name === name))
    : props.properties;
  const objectProps = { ...props, properties,
    description: props.title && props.schema.description ? undefined : props.description };
  const primary = props.schema["x-naim-primary"];
  const visible = new Set([...(Array.isArray(primary) ? primary : []), ...(props.schema.required || [])]);
  const advanced = Array.isArray(primary) ? properties.filter(property => !visible.has(property.name)) : [];
  const invalid = advanced.some(property => fieldErrors(props.errorSchema?.[property.name]));
  const [expanded, setExpanded] = React.useState(false);
  React.useEffect(() => { if (invalid) setExpanded(true); }, [invalid]);
  if (!advanced.length) return <DefaultObjectFieldTemplate {...objectProps} />;
  const main = [...visible].map(name => properties.find(property => property.name === name)).filter(Boolean);
  const disclosure = { name: "__advanced_settings", content: <details key="advanced" className="wf-schema-advanced" open={expanded} onToggle={event => setExpanded(event.currentTarget.open)}>
    <summary aria-label={`${props.title || "Parameters"}: advanced settings`}><svg className="wf-schema-disclosure-icon" width="16" height="16" viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth="1.5" aria-hidden="true"><path d="m9 5 7 7-7 7" /></svg>Advanced settings <span>{invalid ? "Check values" : `${advanced.length} ${advanced.length === 1 ? "field" : "fields"}`}</span></summary>
    <div className="wf-schema-advanced-fields">{advanced.map(property => property.content)}</div>
  </details> };
  return <DefaultObjectFieldTemplate {...objectProps} properties={[...main, disclosure]} />;
}

export default function ExecutorParameters({ id, schema, value, disabled, onChange, Help, uiSchema = {}, formContext }) {
  const templates = React.useMemo(() => ({ ButtonTemplates, ObjectFieldTemplate: ObjectParameters,
    TitleFieldTemplate: function GroupTitle({ id: titleId, title, schema: fieldSchema, required }) {
      return <legend id={titleId} className="wf-field-title"><span>{title}{required ? " *" : ""}</span><WorkflowFieldType field={fieldSchema} />
        {fieldSchema.description && <Help label={title}>{fieldSchema.description}</Help>}
      </legend>;
    },
    WrapIfAdditionalTemplate: function AdditionalField(props) {
      const { id: fieldId, label, schema: fieldSchema, children, classNames = "", style, disabled: unavailable, readonly, onKeyRenameBlur, onRemoveProperty } = props;
      if (!(ADDITIONAL_PROPERTY_FLAG in fieldSchema)) return <div className={`form-group ${classNames}`} style={style}>{children}</div>;
      return <div className={`form-group wf-schema-additional ${classNames}`} style={style}>
        <div className="wf-field"><div className="wf-field-title"><label htmlFor={`${fieldId}-key`}>Field name</label><Help label="Field name">The input name used by this operation. Use a name supported by the selected method.</Help></div>
          <input id={`${fieldId}-key`} className="text-input" defaultValue={label} onBlur={onKeyRenameBlur} disabled={unavailable || readonly} />
        </div>
        {children}<ButtonTemplates.RemoveButton id={`${fieldId}-remove`} disabled={unavailable || readonly} onClick={onRemoveProperty} />
      </div>;
    }, FieldTemplate: function Field(props) {
    const { id: fieldId, label, required, displayLabel, rawDescription, schema: fieldSchema, children, errors, hidden, classNames } = props;
    const Wrap = getTemplate("WrapIfAdditionalTemplate", props.registry, getUiOptions(props.uiSchema));
    if (hidden) return <div hidden>{children}</div>;
    return <Wrap {...props}><div className={`wf-field ${classNames || ""}`}>
      {displayLabel && <div className="wf-field-title"><label htmlFor={fieldId}>{label}{required ? " *" : ""}</label>
        <WorkflowFieldType field={fieldSchema} />
        {rawDescription && <Help label={label}>{rawDescription}</Help>}
      </div>}
      {children}{!displayLabel && !["boolean", "object", "array"].includes(fieldSchema.type) && rawDescription && <Help label={label}>{rawDescription}</Help>}{errors}
    </div></Wrap>;
  } }), [Help]);
  const widgets = React.useMemo(() => ({ TrainingStorageSource, TrainingCredentialSelect, CheckboxWidget: function Checkbox({ id: inputId, label, value, onChange: change, disabled: unavailable, readonly, schema: fieldSchema, rawErrors = [] }) {
    return <span className="wf-schema-toggle"><label htmlFor={inputId}><input id={inputId} type="checkbox" checked={Boolean(value)} disabled={unavailable || readonly} aria-invalid={rawErrors.length > 0} onChange={event => change(event.target.checked)} />{label}</label>
      <WorkflowFieldType field={fieldSchema} />
      {fieldSchema.description && <Help label={label}>{fieldSchema.description}</Help>}
    </span>;
  } }), [Help]);
  return <Form key={id} tagName="div" className="wf-schema-form" idPrefix={id} schema={schema}
    validator={validator} formData={value} disabled={disabled} liveValidate showErrorList={false}
    templates={templates} widgets={widgets} formContext={{...formContext,Help}}
    experimental_defaultFormStateBehavior={defaultFormStateBehavior}
    onChange={event => onChange(event.formData)}
    uiSchema={{ "ui:submitButtonOptions": { norender: true }, "ui:order": schema["x-naim-order"] || [...(schema.required || []), "*"], ...uiSchema }}>
    <span />
  </Form>;
}
