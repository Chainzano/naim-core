#include "naim/control/training/training_workflow_templates.h"

#include <algorithm>
#include <stdexcept>

namespace naim::controller {

namespace {

constexpr int kLevelWidth = 330;
constexpr int kRowHeight = 280;
constexpr int kGpuBudgetHours = 2;

}  // namespace

TrainingWorkflowTemplates::TrainingWorkflowTemplates(const Json& blocks) : blocks_(blocks) {}

TrainingWorkflowTemplates::Json TrainingWorkflowTemplates::Of(const Json& blocks) {
  const TrainingWorkflowTemplates templates(blocks);
  return Json::array({
      templates.Template("speech", "Speech training", "ctc_head", "ctc_evaluate"),
      templates.Template("lora", "LoRA training", "sft_lora", "sft_evaluate"),
  });
}

TrainingWorkflowTemplates::Json TrainingWorkflowTemplates::Template(
    const std::string& id,
    const std::string& name,
    const std::string& training_method,
    const std::string& evaluation_method) const {
  auto training = Node("training", "train", 2, 0);
  training["settings"]["method"] = training_method;
  auto evaluation = Node("evaluation", "evaluate", 3, 0);
  evaluation["settings"]["method"] = evaluation_method;
  return {
      {"id", id},
      {"name", name},
      {"gpu_budget_hours", kGpuBudgetHours},
      {"graph",
       {{"nodes",
         Json::array({Node("model", "model", 0, 0),
                      Node("dataset", "dataset", 0, 1),
                      Node("inputs", "verify", 1, 0),
                      std::move(training),
                      std::move(evaluation),
                      Node("save", "publish", 4, 0)})},
        {"edges",
         Json::array({Edge("model", "training", "model"),
                      Edge("dataset", "inputs", "dataset"),
                      Edge("inputs", "training", "dataset"),
                      Edge("training", "evaluation", "model"),
                      Edge("inputs", "evaluation", "dataset"),
                      Edge("training", "save", "model"),
                      Edge("evaluation", "save", "check")})}}},
  };
}

TrainingWorkflowTemplates::Json TrainingWorkflowTemplates::Node(const std::string& id,
                                                                const std::string& type,
                                                                const int level,
                                                                const int row) const {
  const auto block = std::find_if(blocks_.begin(), blocks_.end(), [&](const Json& item) {
    return item.at("type") == type;
  });
  if (block == blocks_.end()) {
    throw std::logic_error("The training catalogue has no block " + type + ".");
  }
  Json settings = Json::object();
  for (const auto& field : block->at("fields")) {
    settings[field.at("key").get<std::string>()] = field.value("default", Json());
  }
  return {
      {"id", id},
      {"type", type},
      {"version", 1},
      {"settings", std::move(settings)},
      {"position", {{"x", level * kLevelWidth}, {"y", row * kRowHeight}}},
  };
}

TrainingWorkflowTemplates::Json TrainingWorkflowTemplates::Edge(const std::string& source,
                                                                const std::string& target,
                                                                const std::string& input) {
  return {
      {"id", source + "-" + target + "-" + input},
      {"source", source},
      {"target", target},
      {"targetHandle", input},
      {"sourceHandle", "output"},
  };
}

}  // namespace naim::controller
