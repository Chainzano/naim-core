#include "naim/control/plane/plane_template.h"

#include <regex>
#include <stdexcept>
#include <utility>

#include "naim/control/plane/plane_schema.h"

namespace naim::controller {

using nlohmann::json;

json PlaneTemplate::Build(const std::string& plane_mode, const Selection& selection,
                          const json& library) {
  static const auto templates = json::parse(
#include "plane_templates.inc"
  );
  const auto found = templates.find(plane_mode);
  if (found == templates.end()) {
    throw std::out_of_range("no template for plane mode '" + plane_mode +
                            "'; use llm or compute");
  }
  if (plane_mode != "llm" && selection.HasModel()) {
    throw std::invalid_argument("only an llm plane has a model");
  }
  json result = *found;
  auto& state = result.at("desired_state_v2");
  if (selection.plane_name) {
    SetName(&state, *selection.plane_name);
  }
  if (selection.node) {
    state["placement"]["execution_node"] = *selection.node;
  }
  if (selection.model) {
    SetModel(&state, LibraryModel::Find(library, *selection.model));
  }
  if (selection.additional_model) {
    AddModel(&state, LibraryModel::Find(library, *selection.additional_model));
  }
  if (selection.voice_listener_model) {
    SetVoiceModel(&state, LibraryModel::kVoiceListener,
                  LibraryModel::Find(library, *selection.voice_listener_model));
  }
  if (selection.voice_maker_model) {
    SetVoiceModel(&state, LibraryModel::kVoiceMaker,
                  LibraryModel::Find(library, *selection.voice_maker_model));
  }
  // Only the operator knows which GPU the voice service can share.
  if (selection.voice_listener_model || selection.voice_maker_model) {
    result.at("missing").push_back("/worker/gpu_device");
  }
  json missing = json::array();
  for (const auto& field : result.at("missing")) {
    if (!state.contains(json::json_pointer(field.get<std::string>()))) {
      missing.push_back(field);
    }
  }
  result["missing"] = std::move(missing);
  return result;
}

void PlaneTemplate::SetName(json* state, const std::string& plane_name) {
  const auto pattern = PlaneSchema::Document()
                           .at("properties")
                           .at("plane_name")
                           .at("pattern")
                           .get<std::string>();
  if (!std::regex_match(plane_name, std::regex(pattern))) {
    throw std::invalid_argument("plane_name must agree with " + pattern);
  }
  (*state)["plane_name"] = plane_name;
  (*state)["network"]["server_name"] = plane_name + ".local";
  if (state->contains("model")) {
    (*state)["model"]["served_model_name"] = plane_name;
  }
}

void PlaneTemplate::SetModel(json* state, const LibraryModel& model) {
  // vLLM serves a model directory (safetensors, FP8) as it is. GGUF and other
  // files go through llama.cpp.
  const bool directory = model.Format() == "model-directory";
  const auto quantization = model.Quantization();
  auto& section = (*state)["model"];
  section["source"] = {{"type", "library"}, {"ref", model.Name()}, {"path", model.Path()}};
  auto& files = section["materialization"];
  files["mode"] = "prepare_on_worker";
  files["local_path"] = model.Path();
  files["source_paths"] = model.Paths();
  files["source_quantization"] = quantization;
  files["desired_output_format"] = directory ? "model-directory" : "gguf";
  files["quantization"] = quantization;
  files["keep_source"] = false;
  files["writeback"] = {{"enabled", true}, {"if_missing", true}};
  if (!model.Format().empty()) {
    files["source_format"] = model.Format();
  }
  if (const auto node = model.Node()) {
    files["source_node_name"] = *node;
    files["writeback"]["target_node_name"] = *node;
  }
  if (directory) {
    (*state)["runtime"]["engine"] = "vllm";
    // Only llama.cpp has replicas.
    state->erase("infer");
  }
}

void PlaneTemplate::AddModel(json* state, const LibraryModel& model) {
  json entry{{"name", "model-1"}};
  entry["model"] = {
      {"source", {{"type", "library"}, {"ref", model.Name()}, {"path", model.Path()}}},
      {"materialization", {{"mode", "reference"}, {"local_path", model.Path()}}},
      {"served_model_name", model.ServedName()}};
  (*state)["models"] = json::array({std::move(entry)});
}

void PlaneTemplate::SetVoiceModel(json* state, const std::string& service,
                                  const LibraryModel& model) {
  if (model.VoiceService() != service) {
    throw std::invalid_argument("the model " + model.Name() + " is not a model for features." +
                                service);
  }
  json source{{"type", "library"}, {"path", model.Path()}, {"paths", model.Paths()}};
  if (const auto node = model.Node()) {
    source["node"] = *node;
  }
  (*state)["features"][service] = {{"enabled", true},
                                   {"model",
                                    {{"name", model.Name()},
                                     {"source", std::move(source)},
                                     {"mount_path", model.VoiceMountPath()}}}};
  // A voice service without resources runs on the CPU.
  const auto* resources = service == LibraryModel::kVoiceListener ? "voice_module" : "voice_maker";
  (*state)["resources"][resources] = {{"gpu_enabled", true}};
}

}  // namespace naim::controller
