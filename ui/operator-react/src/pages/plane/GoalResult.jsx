import { Fragment } from "react";
import ReactMarkdown from "react-markdown";
import remarkGfm from "remark-gfm";
import { parseGoalResult, resultFields } from "../../office.js";

// The answer of a goal is Markdown from the model. Raw HTML in it is not
// rendered, and links open in a new tab.
const COMPONENTS = {
  a: ({ node: _node, ...props }) => <a {...props} target="_blank" rel="noreferrer noopener" />,
  table: ({ node: _node, ...props }) => (
    <div className="office-result-table">
      <table {...props} />
    </div>
  ),
};

// A JSON answer (a goal with a result schema) is shown as named fields.
function ResultRecord({ record }) {
  const fields = resultFields(record);
  const values = fields.filter((field) => field.kind === "value");
  return (
    <div className="office-result-record">
      {values.length ? (
        <dl className="office-result-facts">
          {values.map((field) => (
            <Fragment key={field.key}>
              <dt>{field.label}</dt>
              <dd>{field.text}</dd>
            </Fragment>
          ))}
        </dl>
      ) : null}
      {fields.filter((field) => field.kind !== "value").map((field) => (
        <section key={field.key} className="office-result-field">
          <h4>{field.label}</h4>
          <ResultField field={field} />
        </section>
      ))}
    </div>
  );
}

function ResultField({ field }) {
  if (field.kind === "text") return <p className="office-result-text">{field.text}</p>;
  if (field.kind === "group") return <ResultRecord record={field.value} />;
  if (!field.items.length) return <p className="office-result-none">none</p>;
  if (field.kind === "groups") return <ResultList items={field.items} />;
  return (
    <ul className={field.kind === "ids" ? "office-result-ids" : "office-result-list"}>
      {field.items.map((item, index) => (
        <li key={index}>{field.kind === "ids" ? <code>{item}</code> : item}</li>
      ))}
    </ul>
  );
}

function ResultList({ items }) {
  return (
    <ol className="office-result-items">
      {items.map((item, index) => (
        <li key={index}>
          {item && typeof item === "object" && !Array.isArray(item) ? <ResultRecord record={item} /> : String(item)}
        </li>
      ))}
    </ol>
  );
}

export default function GoalResult({ text }) {
  const structured = parseGoalResult(text);
  if (structured) {
    return (
      <div className="office-result is-structured">
        {Array.isArray(structured) ? <ResultList items={structured} /> : <ResultRecord record={structured} />}
        <details className="office-result-json">
          <summary>Show JSON</summary>
          <pre>{JSON.stringify(structured, null, 2)}</pre>
        </details>
      </div>
    );
  }
  return (
    <div className="office-result">
      <ReactMarkdown remarkPlugins={[remarkGfm]} components={COMPONENTS}>
        {text}
      </ReactMarkdown>
    </div>
  );
}
