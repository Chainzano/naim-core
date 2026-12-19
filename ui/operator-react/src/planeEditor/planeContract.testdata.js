import { readFileSync } from "node:fs";

// The schema, the templates and the test planes of the controller. The tests
// use the files of the controller itself, so a change there shows here.

function source(name) {
  return readFileSync(new URL(`../../../../control/src/plane/${name}`, import.meta.url), "utf8");
}

// The JSON is in C++ raw strings that can have more than one part.
function rawJson(name) {
  const text = source(name);
  return JSON.parse(
    text.slice(text.indexOf("{"), text.lastIndexOf("}") + 1).replace(/\)[A-Za-z_]*"\s*R"[A-Za-z_]*\(/g, ""),
  );
}

export const planeSchema = rawJson("plane_schema.inc");
export const planeTemplates = rawJson("plane_templates.inc");
export const planes = JSON.parse(source("plane_schema_planes.json"));
