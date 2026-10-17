#pragma once

#include <nlohmann/json.hpp>
#include <stdexcept>

namespace naim::controller {

// Quality failure is a measured result. Missing or mismatched evidence is an
// execution error. Both must remain distinct in the saved experiment.
inline nlohmann::json TrainingModelAcceptance(const nlohmann::json &model,
                                              const nlohmann::json &checks) {
  using Json = nlohmann::json;
  Json reasons = Json::array();
  bool load_verified = false;
  const auto goal = model.value("goal", Json::object());
  bool quality_verified = goal.value("actual", Json()).is_number() &&
                          goal.value("target", Json()).is_number() &&
                          goal.value("passed", Json()).is_boolean();
  if (model.value("profile_only", false))
    reasons.push_back(
        "A resource profile is not a final model acceptance check.");
  if (model.value("requires_calibration", false))
    throw std::invalid_argument(
        "Calibrate this reader before saving the model.");
  if (model.contains("goal") && !model.at("goal").value("passed", false))
    reasons.push_back("The declared quality goal was not met.");
  if (model.contains("calibration") &&
      !model.at("calibration").value("eligible", false))
    reasons.push_back("The calibration quality limits were not met.");
  for (const auto &check : checks) {
    if (!check.value(
            "complete",
            check.value("evaluation", Json::object()).value("complete", false)))
      throw std::invalid_argument(
          "Connect complete checks for the saved model.");
    const auto candidate = check.value("candidate_id", std::string{});
    const auto evaluated =
        check.value("evaluated_model_result_id", std::string{});
    if ((candidate.empty() && evaluated.empty()) ||
        (!candidate.empty() &&
         candidate != model.value("sha256", std::string{})) ||
        (!evaluated.empty() &&
         evaluated != model.value("workflow_result_id", std::string{})))
      throw std::invalid_argument(
          "The check must identify this exact saved model.");
    if (!check.value("passed", true)) {
      reasons.push_back("A model acceptance check did not pass.");
      for (const auto &reason : check.value("reasons", Json::array()))
        if (reason.is_string())
          reasons.push_back(reason);
    }
    if (!check.value("acceptance_eligible", true))
      reasons.push_back(
          "A connected check is not eligible for final acceptance.");
    for (const auto &limit : check.value("checks", Json::array()))
      if ((limit.value("input", std::string{}) == "quality" ||
           limit.value("input", std::string{}) == "additional_quality") &&
          limit.contains("actual") && limit.at("actual").is_number() &&
          limit.contains("target") && limit.at("target").is_number() &&
          limit.contains("passed") && limit.at("passed").is_boolean())
        quality_verified = true;
    load_verified |= check.value("load_verified", false);
  }
  if (!quality_verified)
    reasons.push_back("No measured quality limit was checked.");
  if (!load_verified)
    reasons.push_back("Target model loading has not been verified.");
  if (checks.empty())
    reasons.push_back("No final model checks were connected.");
  const bool accepted = reasons.empty();
  return {{"schema_version", 1},
          {"complete", true},
          {"passed", accepted},
          {"status", accepted ? "accepted" : "experimental"},
          {"automatic_selection_eligible", accepted},
          {"load_verified", load_verified},
          {"reasons", reasons},
          {"checks", checks}};
}

} // namespace naim::controller
