#pragma once

#include <optional>
#include <string>

#include "naim/control/infra/controller_action.h"

namespace naim::controller {

class IBundleCliService {
 public:
  virtual ~IBundleCliService() = default;

  virtual void ShowDemoPlan() const = 0;
  virtual int RenderDemoCompose(const std::optional<std::string>& node_name) const = 0;
  virtual int InitDb(const std::string& db_path) const = 0;
  virtual int SeedDemo(const std::string& db_path) const = 0;
  virtual int ValidateBundle(std::ostream& out, const std::string& bundle_dir) const = 0;
  virtual int PreviewBundle(
      std::ostream& out,
      const std::string& bundle_dir,
      const std::optional<std::string>& node_name) const = 0;
  virtual int PlanBundle(
      std::ostream& out,
      const std::string& db_path,
      const std::string& bundle_dir) const = 0;
  virtual int ApplyBundle(
      std::ostream& out,
      const std::string& db_path,
      const std::string& bundle_dir,
      const std::string& artifacts_root) const = 0;
  virtual int ApplyStateFile(
      const std::string& db_path,
      const std::string& state_path,
      const std::string& artifacts_root) const = 0;
  virtual int ApplyStateFile(
      const std::string& db_path,
      const std::string& state_path,
      const std::string& artifacts_root,
      bool materialize_artifacts) const = 0;
  virtual int PlanHostOps(
      std::ostream& out,
      const std::string& db_path,
      const std::string& bundle_dir,
      const std::string& artifacts_root,
      const std::optional<std::string>& node_name) const = 0;
  virtual int ImportBundle(
      std::ostream& out,
      const std::string& db_path,
      const std::string& bundle_dir) const = 0;
  virtual int RenderCompose(
      const std::string& db_path,
      const std::optional<std::string>& node_name) const = 0;
  virtual int RenderInferRuntime(const std::string& db_path) const = 0;
  virtual ControllerActionResult ExecuteValidateBundleAction(
      const std::string& bundle_dir) const = 0;
  virtual ControllerActionResult ExecutePreviewBundleAction(
      const std::string& bundle_dir,
      const std::optional<std::string>& node_name) const = 0;
  virtual ControllerActionResult ExecutePlanBundleAction(
      const std::string& db_path,
      const std::string& bundle_dir) const = 0;
  virtual ControllerActionResult ExecutePlanHostOpsAction(
      const std::string& db_path,
      const std::string& bundle_dir,
      const std::string& artifacts_root,
      const std::optional<std::string>& node_name) const = 0;
  virtual ControllerActionResult ExecuteImportBundleAction(
      const std::string& db_path,
      const std::string& bundle_dir) const = 0;
  virtual ControllerActionResult ExecuteApplyBundleAction(
      const std::string& db_path,
      const std::string& bundle_dir,
      const std::string& artifacts_root) const = 0;
};

}  // namespace naim::controller
