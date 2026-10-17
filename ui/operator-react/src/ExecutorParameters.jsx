import React from "react";
import Form from "@rjsf/core";
import validator from "@rjsf/validator-ajv8";
import { getTemplate, getUiOptions } from "@rjsf/utils";

export default function ExecutorParameters({ id, schema, value, disabled, onChange, Help }) {
  const templates = React.useMemo(() => ({ FieldTemplate: function Field(props) {
    const { id: fieldId, label, required, displayLabel, rawDescription, schema: fieldSchema, children, errors, hidden, classNames } = props;
    const Wrap = getTemplate("WrapIfAdditionalTemplate", props.registry, getUiOptions(props.uiSchema));
    if (hidden) return <div hidden>{children}</div>;
    return <Wrap {...props}><div className={`wf-field ${classNames || ""}`}>
      {displayLabel && <div className="wf-field-title"><label htmlFor={fieldId}>{label}{required ? " *" : ""}</label>
        {rawDescription && <Help label={label}>{rawDescription}</Help>}
      </div>}
      {children}{!displayLabel && fieldSchema.type !== "boolean" && rawDescription && <Help label={label}>{rawDescription}</Help>}{errors}
    </div></Wrap>;
  } }), [Help]);
  const widgets = React.useMemo(() => ({ CheckboxWidget: function Checkbox({ id: inputId, label, value, onChange: change, disabled: unavailable, readonly, schema: fieldSchema, rawErrors = [] }) {
    return <span className="wf-schema-toggle"><label htmlFor={inputId}><input id={inputId} type="checkbox" checked={Boolean(value)} disabled={unavailable || readonly} aria-invalid={rawErrors.length > 0} onChange={event => change(event.target.checked)} />{label}</label>
      {fieldSchema.description && <Help label={label}>{fieldSchema.description}</Help>}
    </span>;
  } }), [Help]);
  return <Form tagName="div" className="wf-schema-form" idPrefix={id} schema={schema}
    validator={validator} formData={value} disabled={disabled} liveValidate showErrorList={false}
    templates={templates} widgets={widgets}
    onChange={event => onChange(event.formData)}
    uiSchema={{ "ui:submitButtonOptions": { norender: true } }}>
    <span />
  </Form>;
}
