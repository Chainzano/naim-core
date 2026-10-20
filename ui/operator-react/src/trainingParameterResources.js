import { cudaTrainingNodes } from "./trainingNodeResources.js";

export function withResources(schema, nodes, resources, values = {}, observations = []) {
  if (!schema || typeof schema !== "object") return schema;
  const result = Array.isArray(schema) ? schema.map(value => withResources(value, nodes, resources, values, observations))
    : Object.fromEntries(Object.entries(schema).map(([key, value]) => [key, withResources(value, nodes, resources, values, observations)]));
  let options = {
    "naim:cuda-node": cudaTrainingNodes(nodes, observations).map(node => ({ const: node.value || node.node_name, title: node.label || node.node_name || node.value })),
    "naim:node": nodes.map(node => ({ const: node.value || node.node_name, title: node.label || node.node_name || node.value })),
    "naim:storage": (resources.storage_nodes || []).map(node => ({ const: node.node_name, title: node.node_name })),
    "naim:artifact": (resources.artifacts || []).map(item => ({ const: item.id, title: `${item.name} · ${item.storage_node || item.node_name}` })),
  }[schema.format];
  const resource = schema["x-naim-resource"];
  if (resource) options = (resources[resource.collection] || []).filter(item => {
    if (!(resource.required_fields || []).every(key => item[key] !== undefined)) return false;
    if (!Object.entries(resource.match || {}).every(([key,value]) => Array.isArray(value) ? value.includes(item[key]) : item[key] === value)) return false;
    if (!Object.entries(resource.match_parameter || {}).every(([key,parameter]) => !values[parameter] || item[key] === values[parameter])) return false;
    return Object.entries(resource.match_resource || {}).every(([key,rule]) => {
      if (!values[rule.input]) return true;
      const source = resources[rule.collection]?.find(source => source.id === values[rule.input]);
      const expected = rule.pointer.slice(1).split("/").reduce((value,key) => value?.[key.replaceAll("~1","/").replaceAll("~0","~")], source);
      return expected !== undefined && item[key] === expected;
    });
  }).map(item => ({ const:item.id, title:`${item.name || item.label || item.id}${(item.storage_node || item.node_name || item.artifact?.storage_node_name) ? ` · ${item.storage_node || item.node_name || item.artifact.storage_node_name}` : ""}${(item.dataset_version || item.artifact?.version) ? ` · ${item.dataset_version || item.artifact.version}` : ""}` }));
  if (resource?.allow_empty) options = [{ const:"", title:resource.empty_label || "No selection" }, ...options];
  delete result["x-naim-resource"];
  if (options) { delete result.format; result.oneOf = options.length ? options : [{ const:"", title:schema.format === "naim:cuda-node" ? "No node reports CUDA GPUs" : "No registered resources" }]; }
  return result;
}
