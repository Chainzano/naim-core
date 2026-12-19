// The plane editor saves a stored plane as a JSON merge patch (RFC 7386):
// only the fields that the operator changed go to the controller. A stored
// field that the schema of the editor does not know is the same on both
// sides, so it is never in the patch and stays.

export function isPlainObject(value) {
  return Boolean(value) && typeof value === "object" && !Array.isArray(value);
}

// The state as the controller gets it: no undefined values and no list rows
// without a value.
export function toRequestJson(value) {
  if (Array.isArray(value)) {
    return value.filter((item) => item !== undefined).map(toRequestJson);
  }
  if (!isPlainObject(value)) {
    return value;
  }
  return Object.fromEntries(
    Object.entries(value)
      .filter(([, item]) => item !== undefined)
      .map(([key, item]) => [key, toRequestJson(item)]),
  );
}

// The changes from `before` to `after`. A removed key gets null.
export function buildMergePatch(before, after) {
  const patch = {};
  for (const key of new Set([...Object.keys(before), ...Object.keys(after)])) {
    if (!Object.hasOwn(after, key)) {
      patch[key] = null;
    } else if (isPlainObject(before[key]) && isPlainObject(after[key])) {
      const changes = buildMergePatch(before[key], after[key]);
      if (Object.keys(changes).length > 0) {
        patch[key] = changes;
      }
    } else if (JSON.stringify(before[key]) !== JSON.stringify(after[key])) {
      patch[key] = after[key];
    }
  }
  return patch;
}
