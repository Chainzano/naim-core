// The buttons of the forms that come from a JSON Schema.

function action(label, path) {
  return function SchemaAction({ id, className = "", onClick, disabled, style }) {
    return <button id={id} className={`wf-schema-action ${className}`} type="button" title={label} aria-label={label} disabled={disabled} onClick={onClick} style={style}>
      <svg width="20" height="20" viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth="1.5" strokeLinecap="round" strokeLinejoin="round" aria-hidden="true"><path d={path} /></svg>
    </button>;
  };
}

export const ButtonTemplates = {
  AddButton: action("Add", "M12 5v14M5 12h14"), RemoveButton: action("Remove", "M5 12h14"),
  MoveUpButton: action("Move up", "m6 14 6-6 6 6"), MoveDownButton: action("Move down", "m6 10 6 6 6-6"),
  CopyButton: action("Copy", "M9 9h11v11H9zM4 15V4h11"), ClearButton: action("Clear", "m6 6 12 12M6 18 18 6"),
};
