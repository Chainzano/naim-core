"""Compose source, preparation, framework checks and model saving as a graph."""
import copy

from executors.core_manifest import build as files, field


def prepared_training_inputs(manifest, operation, node_id, parameters):
    """Prepare training-only media on the CPU; keep held-out records separate."""
    generated = build(manifest)
    graph = generated["graph"]
    for edge in graph["edges"]:
        if edge["target"] == "train" and edge["targetHandle"] == "dataset":
            edge.update(source=node_id, sourceHandle="dataset")
    graph["nodes"].append({"id": node_id, "type": "runtime.self." + operation,
        "position": {"x": 0, "y": 0}, "settings": {"node_name": {"$input": "node"},
        "parameters": {"$input": "training", "pick": parameters}}})
    graph["edges"].append({"source": "data-ready", "sourceHandle": "output", "target": node_id, "targetHandle": "dataset"})
    return [generated, saved_dataset(generated)]


def saved_dataset(plan, dataset_format="naim-records-v1"):
    """Replace source preparation with a registered immutable dataset input."""
    plan = copy.deepcopy(plan)
    plan["id"] += "_saved_data"
    plan["label"] += " · saved dataset"
    plan["description"] = "Select a saved dataset version, prepare verified local inputs, train on CUDA, complete final checks and save the model with its acceptance state."
    fields = plan["parameters"]["properties"]
    removed = {"dataset_source_type", "dataset_source", "dataset_revision", "dataset_credential_profile", "dataset_configuration", "dataset_include_patterns", "dataset_endpoint_url", "preparation", "speech_data"}
    for name in removed: fields.pop(name, None)
    fields["dataset_artifact"] = field("Saved dataset", "Choose a verified dataset version by name and storage node. NAIM transfers and checks that exact version before computation.",
        **{"x-naim-resource": {"collection": "artifacts", "match": {"kind": "dataset", "format": dataset_format}}})
    plan["parameters"]["required"] = [name for name in plan["parameters"]["required"] if name not in removed] + ["dataset_artifact"]
    graph = plan["graph"]
    removed_nodes = {"data-source", "prepare", "speech-data"}
    graph["nodes"] = [node for node in graph["nodes"] if node["id"] not in removed_nodes]
    graph["nodes"].append({"id": "saved-data", "label": "Saved dataset", "type": "artifact", "position": {"x": 0, "y": 0}, "settings": {"artifact_id": {"$input": "dataset_artifact"}}})
    graph["edges"] = [edge for edge in graph["edges"] if edge["source"] not in removed_nodes and edge["target"] not in removed_nodes]
    graph["edges"].append({"source": "saved-data", "sourceHandle": "output", "target": "data-ready", "targetHandle": "artifact"})
    if not any(node.get("settings", {}).get("node_name") == {"$input": "storage"} for node in graph["nodes"]):
        fields.pop("storage", None)
        plan["parameters"]["required"] = [name for name in plan["parameters"]["required"] if name != "storage"]
    plan["parameters"]["x-naim-order"] = ["dataset_artifact", *[name for name in plan["parameters"].get("x-naim-order", []) if name in fields or name == "*"]]
    return plan


def dpo_plan(text_plan):
    """Check DPO on held-out pairs against the original base model."""
    plan = copy.deepcopy(text_plan)
    plan["id"] = "dpo_source_to_model"
    plan["label"] = "Language preference training (DPO)"
    plan["description"] = "Train on preference pairs and check the saved model against the original base model on the test split."
    schema = plan["parameters"]
    fields = schema["properties"]
    training = fields["training"]
    training["properties"]["method"].update(enum=["dpo_full"], default="dpo_full")
    for unused in ("input_format", "loss_scope", "lora_rank"):
        training["properties"].pop(unused)
    measure = fields["quality_metric"]
    language_loss, *pair_metrics = measure["oneOf"]
    measure["oneOf"] = [*pair_metrics, {**language_loss, "title": "Held-out DPO loss"}]
    fields["quality_metric"]["default"] = "evaluation.pair_accuracy"
    fields["quality_operator"]["default"] = "gte"
    accuracy_rule = next(rule for rule in schema["allOf"]
                         if rule["if"]["properties"]["quality_metric"]["const"] == measure["default"])
    accuracy_rule["then"]["properties"]["quality_target"] = {"minimum": 0, "maximum": 1}
    fields["quality_target"].update(default=.55, description="For DPO reward accuracy, the default is 55 percent. Set the limit for the selected measure.")
    graph = plan["graph"]
    train = next(node for node in graph["nodes"] if node["id"] == "train")
    train["settings"]["parameters"] = {"$merge": [{"$input": "training"}, {"method": "dpo_full"}]}
    graph["edges"].append({"source": "model-ready", "sourceHandle": "output", "target": "test", "targetHandle": "base_model"})
    return plan


def input_references(value):
    if isinstance(value, dict):
        if isinstance(value.get("$input"), str):
            yield value["$input"]
        for child in value.values():
            yield from input_references(child)
    elif isinstance(value, list):
        for child in value:
            yield from input_references(child)


def saved_model(plan, families=None):
    """Select every model role from checked versions, with no repeated fetch."""
    plan = copy.deepcopy(plan)
    plan["id"] += "_saved_model"
    plan["label"] += " · saved model"
    plan["description"] = "Select each required model by name, prepare its checked files on the compute node, train, complete final checks and save the result."
    fields = plan["parameters"]["properties"]
    graph = plan["graph"]
    sources = [node for node in graph["nodes"] if node["type"] == "runtime.naim-files.fetch_model"]
    sources.sort(key=lambda node: node["id"] != "model-source")
    replaced, removed, selections = {}, set(), []
    for source in sources:
        role = source["id"].removesuffix("-source")
        parameter = role.replace("-", "_") + "_artifact"
        node_id = "saved-" + role
        if parameter in fields or any(node["id"] == node_id for node in graph["nodes"]):
            raise ValueError("The saved model role conflicts with an existing graph input.")
        source_parameter = source["settings"]["parameters"].get("source", {})
        source_field = fields.get(source_parameter.get("$input"), {}) if isinstance(source_parameter, dict) else {}
        title = "Saved model" if role == "model" else "Saved model · " + source_field.get("title", role).removesuffix(" repository")
        description = "Select a compatible checked model version for this role. NAIM transfers its exact weights before computation."
        if source_field.get("description"):
            description += " " + source_field["description"]
        match = {"kind": "model"}
        if role == "model" and families:
            match["family"] = families
        fields[parameter] = field(title, description,
            **{"x-naim-resource": {"collection": "artifacts", "match": match}})
        selections.append(parameter)
        removed.update(input_references(source["settings"]))
        replaced[source["id"]] = node_id
        graph["nodes"].append({"id": node_id, "label": title, "type": "artifact",
            "position": source["position"], "settings": {"artifact_id": {"$input": parameter}}})
    graph["nodes"] = [node for node in graph["nodes"] if node["id"] not in replaced]
    for edge in graph["edges"]:
        if edge["source"] in replaced:
            edge["source"] = replaced[edge["source"]]
        if edge["target"] in replaced:
            raise ValueError("A model source with incoming dependencies needs an explicit saved-model graph.")
    remaining = set(input_references(graph))
    removed.difference_update(remaining)
    for name in removed:
        fields.pop(name, None)
    plan["parameters"]["required"] = [name for name in plan["parameters"]["required"] if name not in removed] + selections
    order = [name for name in plan["parameters"].get("x-naim-order", []) if name in fields or name == "*"]
    plan["parameters"]["x-naim-order"] = [*selections, *order]
    return plan


def with_saved_model_plans(manifest):
    plans = manifest.get("plans", [])
    manifest["plans"] = [variant for plan in plans for variant in
                         ([plan, saved_model(plan, manifest["families"])] if "model_source" in plan["parameters"]["properties"] else [plan])]
    return manifest


def build(manifest, dataset=True, base_model=True, feature_stage=None, extra_models=None):
    training = copy.deepcopy(manifest["operations"][0]["parameters"])
    training["x-naim-primary"] = [key for key in ["method", "task", "feature_columns", "label_column", "learning_rate", "batch_size", "gradient_accumulation_steps", "max_steps", "profile_only"] if key in training["properties"]]
    source_fields = files(manifest["image"])["operations"][0]["parameters"]["properties"]
    quality_metrics = next(operation for operation in manifest["operations"] if operation["id"] == "evaluate").get("metrics", [])
    binding = lambda key: {"$input": key}
    node = lambda key, kind, settings, label=None: {"id": key, "type": kind, "settings": settings, "position": {"x": 0, "y": 0}, **({"label": label} if label else {})}
    edge = lambda source, handle, target, port: {"source": source, "sourceHandle": handle, "target": target, "targetHandle": port}
    parameters = {
        "storage": field("Source storage node", "Acquire and retain original source files on this node. The experiment output storage holds final verified archives.", format="naim:storage"),
        "node": field("Compute node", "Prepare verified local inputs and run this framework on this node.", format="naim:cuda-node"),
        "gpus": field("CUDA GPU IDs", "Explicit GPUs for model work. File preparation does not allocate a GPU.", "array", items={"type": "string", "minLength": 1}, minItems=1, maxItems=1, uniqueItems=True, default=["0"]),
        "training": {**copy.deepcopy(training), "title": "Training settings", "description": "Framework method, update limits and checkpoint settings."},
        "training_minutes": field("Training time limit · minutes", "The maximum training action time. The step limit can finish training earlier.", "number", minimum=.1, maximum=10080, default=30),
        "release_workspaces": field("Release completed local workspaces", "After checks and model saving, verify canonical storage files again, retain logs and remove completed working copies. Failed attempts remain available for recovery.", "boolean", default=False),
        "quality_metric": field("Quality metric path", "The numeric field to check, such as evaluation.eval_loss or evaluation.accuracy. Use the framework report's exact path.", minLength=1),
        "quality_operator": field("Quality limit direction", "Use at most for error and loss, or at least for accuracy and reward.", oneOf=[{"const": "lte", "title": "At most"}, {"const": "gte", "title": "At least"}], default="lte"),
        "quality_target": field("Quality limit", "The required measured quality. An unmet limit saves an experimental model with its reasons.", "number"),
    }
    if quality_metrics:
        parameters["quality_metric"] = field("Quality measure", "Choose a measured result from the complete held-out check. Accuracy and error rates use fractions: 0.9 means 90%. Loss measures do not directly measure perceptual or semantic quality.",
            oneOf=[{"const": "evaluation." + item["key"], "title": item["label"]} for item in quality_metrics], default="evaluation." + quality_metrics[0]["key"])
        parameters["quality_operator"]["default"] = "gte" if quality_metrics[0]["direction"] == "maximize" else "lte"
    nodes, edges = [], []
    compute = {"node_name": binding("node"), "gpu_ids": binding("gpus")}
    train = node("train", "runtime.self.train", {**compute, "max_minutes": binding("training_minutes"), "parameters": binding("training")})
    nodes.append(train)
    if dataset:
        prepare = copy.deepcopy(next(operation for operation in files(manifest["image"])["operations"] if operation["id"] == "prepare")["parameters"])
        prepare["x-naim-primary"] = ["format", "field_mapping", "file_columns", "split_mode", "split_mapping"]
        parameters.update({"dataset_source_type": {**source_fields["source_type"], "default": "huggingface"},
                           "dataset_source": {**source_fields["source"], "title": "Original dataset source"},
                           "dataset_revision": source_fields["revision"],
                           "dataset_configuration": source_fields["configuration"],
                           "dataset_include_patterns": {**source_fields["include_patterns"], "title": "Dataset file patterns"},
                           "dataset_endpoint_url": source_fields["endpoint_url"],
                           "preparation": {**prepare, "title": "Dataset preparation", "description": "Map source columns and preserve or create independent data splits."}})
        parameters["dataset_credential_profile"] = field("Dataset access", "Leave empty for public data. A private profile must match the source storage node and allowed repository or S3 path.", default="",
            **{"x-naim-resource": {"collection": "credential_profiles", "allow_empty": True, "empty_label": "Public source · no credential", "match_parameter": {"node_name": "storage", "kind": "dataset_source_type"}}})
        nodes.extend([node("data-source", "runtime.naim-files.fetch_dataset", {"node_name": binding("storage"),
                          "parameters": {key: binding(parameter) for key, parameter in {
                              "source_type": "dataset_source_type", "source": "dataset_source", "revision": "dataset_revision", "credential_profile": "dataset_credential_profile",
                              "configuration": "dataset_configuration", "include_patterns": "dataset_include_patterns", "endpoint_url": "dataset_endpoint_url"}.items()}}),
                      node("prepare", "runtime.naim-files.prepare", {"node_name": binding("storage"), "parameters": binding("preparation")}),
                      node("data-ready", "runtime.naim-files.materialize", {"node_name": binding("node"), "parameters": {}}, "Prepare dataset on compute node")])
        edges.extend([edge("data-source", "output", "prepare", "dataset"), edge("prepare", "dataset", "data-ready", "artifact"), edge("data-ready", "output", "train", "dataset")])
    if base_model:
        parameters.update({"model_source": field("Base model repository", "Hugging Face model repository. Its resolved commit is saved with the artifact.", minLength=1),
                           "model_revision": field("Model revision", "Resolve this revision to a fixed source commit before training.", default="main"),
                           "model_include_patterns": {**source_fields["include_patterns"], "title": "Base model file patterns", "description": "Download only the model files you need. Leave empty for the full repository. Include configuration, tokenizer and all weight shards for the selected model format."}})
        parameters["model_credential_profile"] = field("Base model access", "Leave empty for a public model. Select a node-sealed Hugging Face profile for a private or gated model.", default="",
            **{"x-naim-resource": {"collection": "credential_profiles", "allow_empty": True, "empty_label": "Public source · no credential", "match": {"kind": "huggingface"}, "match_parameter": {"node_name": "storage"}}})
        nodes.extend([node("model-source", "runtime.naim-files.fetch_model", {"node_name": binding("storage"),
                          "parameters": {"source_type": "huggingface", "source": binding("model_source"), "revision": binding("model_revision"), "credential_profile": binding("model_credential_profile"), "include_patterns": binding("model_include_patterns")}}),
                      node("model-ready", "runtime.naim-files.materialize", {"node_name": binding("node"), "parameters": {}}, "Prepare model on compute node")])
        edges.extend([edge("model-source", "output", "model-ready", "artifact"), edge("model-ready", "output", "train", "model")])
    nodes.extend([node("test", "runtime.self.evaluate", {**compute, "parameters": {"split": "test"}}),
                  node("acceptance", "runtime.naim-checks.acceptance", {"node_name": binding("node"),
                      "parameters": {"target_node": binding("node"), "limits": [{"input": "quality", "metric": binding("quality_metric"), "operator": binding("quality_operator"), "target": binding("quality_target")}]}}),
                  node("save", "register_model", {"name": {"$context": "/experiment/output_name"}})])
    edges.extend([edge("train", "model", "test", "model"), edge("train", "model", "acceptance", "model"),
                  edge("test", "report", "acceptance", "quality"), edge("test", "report", "acceptance", "device"),
                  edge("train", "model", "save", "model"), edge("acceptance", "checks", "save", "checks")])
    if dataset: edges.append(edge("data-ready", "output", "test", "dataset"))
    if feature_stage:
        nodes.append(node("features", "runtime.self." + feature_stage, {**compute, "parameters": {}}))
        edges.extend([edge("data-ready", "output", "features", "dataset"), edge("features", "features", "train", "features"), edge("features", "features", "test", "features")])
    for dependency in extra_models or []:
        key = dependency["id"]
        parameters[key + "_source"] = field(dependency["label"], dependency["description"], default=dependency["repository"], minLength=1)
        parameters[key + "_revision"] = field(dependency["label"] + " revision", "Resolve this component to a fixed source commit on storage.", default="main")
        nodes.extend([node(key + "-source", "runtime.naim-files.fetch_model", {"node_name": binding("storage"),
                          "parameters": {"source_type": "huggingface", "source": binding(key + "_source"), "revision": binding(key + "_revision")}}),
                      node(key + "-ready", "runtime.naim-files.materialize", {"node_name": binding("node"), "parameters": {}}, "Prepare " + dependency["label"])])
        edges.append(edge(key + "-source", "output", key + "-ready", "artifact"))
        for target, port in dependency["targets"]: edges.append(edge(key + "-ready", "output", target, port))
    for index, block in enumerate(nodes): block["position"] = {"x": index * 330, "y": 0}
    required = ["storage", "node", "gpus", "training", "quality_metric", "quality_target"]
    if dataset: required.extend(["dataset_source_type", "dataset_source", "preparation"])
    if base_model: required.append("model_source")
    if not any("storage" in input_references(node) for node in nodes):
        parameters.pop("storage")
        required.remove("storage")
    schema = {"type": "object", "properties": parameters, "required": required, "additionalProperties": False}
    order = ["storage", "dataset_source_type", "dataset_source", "dataset_credential_profile", "dataset_configuration", "dataset_revision", "dataset_include_patterns", "dataset_endpoint_url", "preparation", "model_source", "model_credential_profile", "model_revision", "model_include_patterns"]
    order.extend(name for dependency in extra_models or [] for name in [dependency["id"] + "_source", dependency["id"] + "_revision"])
    order.extend(["node", "gpus", "training", "training_minutes", "quality_metric", "quality_operator", "quality_target", "release_workspaces"])
    schema["x-naim-order"] = [name for name in order if name in parameters] + ["*"]
    if quality_metrics:
        schema["allOf"] = [{"if": {"properties": {"quality_metric": {"const": "evaluation." + item["key"]}}, "required": ["quality_metric"]},
                            "then": {"properties": {"quality_operator": {"const": "gte" if item["direction"] == "maximize" else "lte"}}}}
                           for item in quality_metrics]
    if "tabular" in manifest["families"]:
        schema.setdefault("allOf", []).append({
            "if": {"properties": {"training": {"properties": {"task": {"const": "regression"}}, "required": ["task"]}}, "required": ["training"]},
            "then": {"properties": {"quality_metric": {"const": "evaluation.rmse"}}},
            "else": {"properties": {"quality_metric": {"const": "evaluation.accuracy"}}}})
    nodes.append(node("model-report", "model_report", {}))
    edges.extend([edge("train", "model", "model-report", "model"),
                  edge("test", "report", "model-report", "checks"),
                  edge("save", "output", "model-report", "after")])
    nodes.append(node("release-workspaces", "release_workspaces", {
        "enabled": binding("release_workspaces"), "options": {"source_run": ""}}))
    edges.append(edge("save", "output", "release-workspaces", "after"))
    return {"id": "source_to_model", "label": manifest["label"] + " · source to saved model",
            "description": "Acquire data on storage, prepare verified inputs, train on CUDA, run complete checks and save the result with its acceptance state.",
            "parameters": schema,
            "graph": {"nodes": nodes, "edges": edges, "auto_layout": True}}
