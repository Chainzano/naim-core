import validator from "@rjsf/validator-ajv8";
import { deepEquals, getDefaultFormState, retrieveSchema, sanitizeDataForNewSchema } from "@rjsf/utils";

export const defaultFormStateBehavior = { arrayMinItems: { populate: "requiredOnly" }, constAsDefaults: "skipOneOf" };

export function parameterDefaults(schema) {
  const declared = Object.fromEntries(Object.entries(schema.properties || {}).filter(([, field]) => "default" in field)
    .map(([key, field]) => [key, structuredClone(field.default)]));
  return getDefaultFormState(validator, schema, declared, undefined, false, defaultFormStateBehavior);
}

export function reconcileParameterChange(schema, previous, proposed) {
  let before = previous, next = proposed;
  // A dependent choice can change another conditional choice. Let the schema
  // library resolve the chain without rules for particular models or fields.
  for (let pass = 0; pass < 32; pass += 1) {
    const oldSchema = retrieveSchema(validator, schema, schema, before);
    const newSchema = retrieveSchema(validator, schema, schema, next);
    if (deepEquals(oldSchema, newSchema)) return next;
    const sanitized = sanitizeDataForNewSchema(validator, schema, newSchema, oldSchema, next);
    const updated = getDefaultFormState(validator, schema, sanitized, undefined, false, defaultFormStateBehavior);
    if (deepEquals(updated, next)) return next;
    before = next; next = updated;
  }
  // Keep validation visible if an installed schema has a conflicting cycle.
  // The server validates the same schema before any graph can start.
  return next;
}
