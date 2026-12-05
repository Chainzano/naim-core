import ReactMarkdown from "react-markdown";
import remarkGfm from "remark-gfm";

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

export default function GoalResult({ text }) {
  return (
    <div className="office-result">
      <ReactMarkdown remarkPlugins={[remarkGfm]} components={COMPONENTS}>
        {text}
      </ReactMarkdown>
    </div>
  );
}
