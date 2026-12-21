#pragma once

#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>

namespace naim::controller {

inline bool CompleteTrainingHoldout(const nlohmann::json &report,
                                    const std::string &dataset) {
  using Json = nlohmann::json;
  const auto split = report.value("split", std::string{});
  const auto id = report.value("dataset_manifest_sha256", std::string{});
  const auto coverage = report.value("coverage", Json::object());
  const auto rows = coverage.value("source_rows", Json());
  const auto metrics = report.value("evaluation", Json::object());
  const auto measured = metrics.value("scored_rows", metrics.value("rows", metrics.value("episodes", Json())));
  return report.value("evidence_version", 0) == 2 &&
         (split == "test" || split == "accented-test") &&
         !id.empty() && (dataset.empty() || id == dataset) &&
         rows.is_number_integer() && rows > 0 && measured == rows &&
         coverage.value("evaluated_rows", Json()) == rows &&
         !coverage.value("sampled", true) &&
         coverage.value("overlap_rows", -1) == 0 &&
         report.value("complete", metrics.value("complete", false)) &&
         report.value("passed", false) &&
         report.value("acceptance_eligible", true) &&
         !report.value("profile_only", false);
}

inline bool TrainingLoadVerified(const nlohmann::json &report,
                                 const std::string &target) {
  const auto node = report.value("node_name", std::string{});
  return report.value("evidence_version", 0) == 2 &&
         report.value("load_verified", false) &&
         report.value("passed", false) && !node.empty() &&
         (target.empty() || target == node) && report.contains("gpu_ids") &&
         report.at("gpu_ids").is_array() && !report.at("gpu_ids").empty();
}

// Quality failure is a measured result. Missing or mismatched evidence is an
// execution error. Both must remain distinct in the saved experiment.
inline nlohmann::json TrainingModelAcceptance(const nlohmann::json &model,
                                              const nlohmann::json &checks) {
  using Json = nlohmann::json;
  Json reasons = Json::array();
  bool load_verified = false;
  bool quality_verified = false;
  bool ordinary = false, accented = false;
  const auto dataset = model.value("quality_dataset_id",
                                   model.value("dataset_manifest_sha256", std::string{}));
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
    if (check.value("evidence_version", 0) != 2) {
      reasons.push_back("Repeat the check with current acceptance evidence.");
      continue;
    }
    if (check.contains("evidence")) {
      const auto &evidence = check.at("evidence");
      const auto policy = check.value("policy", Json::object());
      const auto target = policy.value("target_node", std::string{});
      const auto device = evidence.value("device", Json::object());
      load_verified = check.value("load_verified", false) &&
                      device.value("candidate_id", std::string{}) == candidate &&
                      TrainingLoadVerified(device, target);
      for (const auto &limit : check.value("checks", Json::array())) {
        const auto input = limit.value("input", std::string{});
        if (input != "quality" && input != "additional_quality")
          continue;
        const auto report = evidence.value(input, Json::object());
        if (candidate.empty() || report.value("candidate_id", std::string{}) != candidate ||
            !CompleteTrainingHoldout(report, dataset) ||
            !limit.value("passed", false) ||
            !limit.value("actual", Json()).is_number() ||
            !limit.value("target", Json()).is_number()) {
          reasons.push_back("The quality limit needs complete held-out measurements.");
          continue;
        }
        quality_verified = true;
      }
    } else {
      const auto split = check.value("split", std::string{});
      const auto wer = check.value("evaluation", Json::object()).value("wer", Json());
      if (dataset.empty() || !CompleteTrainingHoldout(check, dataset) ||
          !TrainingLoadVerified(check, model.value("node_name", std::string{})) ||
          !wer.is_number() || wer < 0 || !model.contains("max_test_wer") ||
          wer > model.at("max_test_wer")) {
        reasons.push_back("A speech test is incomplete or exceeds the WER limit.");
        continue;
      }
      ordinary |= split == "test";
      accented |= split == "accented-test";
      quality_verified = ordinary && accented;
      load_verified = quality_verified;
    }
  }
  if (!quality_verified)
    reasons.push_back("No measured quality limit was checked.");
  if (!load_verified)
    reasons.push_back("Target model loading has not been verified.");
  if (checks.empty())
    reasons.push_back("No final model checks were connected.");
  const bool accepted = reasons.empty();
  return {{"schema_version", 2},
          {"complete", true},
          {"passed", accepted},
          {"status", accepted ? "accepted" : "experimental"},
          {"automatic_selection_eligible", accepted},
          {"load_verified", load_verified},
          {"reasons", reasons},
          {"checks", checks}};
}

} // namespace naim::controller
