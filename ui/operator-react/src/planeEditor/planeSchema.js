// The controller gives the JSON Schema of a plane. It has the fields, the
// help texts, the defaults and the limits. This file adds the titles, finds
// the field of a server message and reads conditions of the runtime engine.
import validator from "@rjsf/validator-ajv8";
import { retrieveSchema } from "@rjsf/utils";
import { isPlainObject } from "./formPatch.js";
import { FIELD_TITLES, TITLE_WORDS } from "./presentation.js";

export function fieldTitle(name) {
  if (FIELD_TITLES[name]) {
    return FIELD_TITLES[name];
  }
  const text = String(name).split("_").map((word) => TITLE_WORDS[word] || word).join(" ");
  return text.charAt(0).toUpperCase() + text.slice(1);
}

// Returns the schema for the fields of the form: each field has a title. The
// schema uses anyOf and oneOf for conditions between fields, which the form
// library would show as a choice. The check of the values uses all of them.
export function formSchema(schema) {
  if (Array.isArray(schema)) {
    return schema.map(formSchema);
  }
  if (!schema || typeof schema !== "object") {
    return schema;
  }
  return Object.fromEntries(
    Object.entries(schema).filter(([key]) => key !== "anyOf" && key !== "oneOf").map(([key, value]) => {
      if (key === "properties") {
        return [key, Object.fromEntries(
          Object.entries(value).map(([name, field]) => [
            name,
            field && typeof field === "object" ? { title: fieldTitle(name), ...formSchema(field) } : field,
          ]),
        )];
      }
      return [key, ["default", "enum", "examples", "const", "if", "not"].includes(key) ? value : formSchema(value)];
    }),
  );
}

export function resolveRef(schema, root) {
  let node = schema;
  // A field of an additional model is a field of the plane or null.
  while (node?.$ref || node?.anyOf?.[0]?.$ref) {
    const ref = node.$ref || node.anyOf[0].$ref;
    node = ref.slice(2).split("/").reduce((value, key) => value?.[key], root);
  }
  return node;
}

// The path of the field that a server message names, for example
// "desired-state v2 runtime.kv_cache_dtype has an unsupported value".
export function messagePath(message, schema) {
  const words = String(message).match(/[a-z][a-z0-9_]*(?:\[\d*\]|\.[a-z0-9_]+)*/g) || [];
  for (const word of words) {
    const path = [];
    let node = schema;
    for (const key of word.replaceAll("[", ".").replaceAll("]", "").split(".")) {
      const current = resolveRef(node, schema);
      const next = /^\d+$/.test(key) && current?.items ? current.items : current?.properties?.[key];
      if (!next) {
        break;
      }
      path.push(/^\d+$/.test(key) ? Number(key) : key);
      node = next;
    }
    // A single word is usually text, for example "model" or "runtime".
    if (path.length > 1 || path[0] === "plane_name" || (path.length === 1 && message.startsWith(`desired-state v2 ${path[0]}`))) {
      return path;
    }
  }
  return null;
}

// The messages in the form of the form library.
export function errorSchemaOf(errors) {
  const result = {};
  for (const { path, message } of errors) {
    if (!path) {
      continue;
    }
    const target = path.reduce((node, key) => (node[key] ??= {}), result);
    target.__errors = [...(target.__errors || []), message];
  }
  return result;
}

function isRefused(field, value) {
  return field === false || (isPlainObject(field) && (
    ("const" in field && field.const !== value) ||
    (Array.isArray(field.enum) && !field.enum.includes(value)) ||
    (field.maxProperties === 0 && Object.keys(value).length > 0)
  ));
}

// The paths of the values that the schema does not permit together with the
// other values of the plane. Lists are not included.
export function refusedPaths(plane, schema, field = schema, path = []) {
  const { properties = {} } = retrieveSchema(validator, field, schema, plane);
  return Object.entries(plane).flatMap(([key, value]) => {
    if (value === undefined || !Object.hasOwn(properties, key)) {
      return [];
    }
    if (isRefused(properties[key], value)) {
      return [[...path, key]];
    }
    return isPlainObject(value) ? refusedPaths(value, schema, properties[key], [...path, key]) : [];
  });
}

// All messages of a field and of its children.
export function errorMessages(errorSchema) {
  return Object.entries(errorSchema || {}).flatMap(([key, value]) =>
    key === "__errors" ? value || [] : errorMessages(value),
  );
}

// Returns [{ path, message }] for the fields that do not agree with the schema.
export function schemaErrors(plane, schema) {
  return fieldErrors(validator.validateFormData(plane, schema, undefined, readableErrors).errorSchema);
}

// The messages of a field and of its children with their paths.
export function fieldErrors(errorSchema, path = []) {
  return Object.entries(errorSchema || {}).flatMap(([key, value]) =>
    key === "__errors"
      ? (value || []).map((message) => ({ path, message }))
      : fieldErrors(value, [...path, /^\d+$/.test(key) ? Number(key) : key]),
  );
}

const CONDITION_KEYWORDS = new Set(["if", "anyOf", "oneOf", "allOf", "false schema", "not"]);

// The validator also names each condition that failed. The fields below the
// condition have the useful message, so a condition shows only alone.
function readableErrors(errors) {
  const useful = errors.filter((error) => !CONDITION_KEYWORDS.has(error.name));
  const shown = useful.length > 0
    ? errors.filter((error) => useful.includes(error) || !useful.some((item) => (item.property || "").startsWith(error.property || "")))
    : errors;
  return shown.map((error) => ({ ...error, message: readableMessage(error) }));
}

function readableMessage(error) {
  switch (error.name) {
    case "required":
      return "This field is necessary.";
    case "minLength":
    case "minItems":
      return "This field cannot be empty.";
    case "pattern":
      return "This value does not have the permitted format.";
    case "false schema":
    case "maxProperties":
      return "This field is not permitted here.";
    case "const":
      return `The only permitted value here is ${JSON.stringify(error.params.allowedValue)}.`;
    case "enum":
      return `The permitted values here are: ${error.params.allowedValues.map((value) => JSON.stringify(value)).join(", ")}.`;
    case "if":
    case "anyOf":
    case "oneOf":
    case "allOf":
    case "not":
      return "These fields do not go together. See the help of the fields.";
    default:
      return error.message;
  }
}

// The title of a field with its sections, for example "Runtime engine / Workers".
export function pathTitle(path) {
  return path.map((key) => (typeof key === "number" ? String(key + 1) : fieldTitle(key))).join(" / ");
}
