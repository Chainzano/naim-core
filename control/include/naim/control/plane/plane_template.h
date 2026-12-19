#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/model/library_model.h"

namespace naim::controller {

// The desired state that an editor starts a new plane with.
class PlaneTemplate final {
 public:
  // The values of the new plane. A model is the id or the path of an item of
  // the model library.
  struct Selection {
    std::optional<std::string> plane_name = {};
    std::optional<std::string> node = {};
    std::optional<std::string> model = {};
    std::optional<std::string> additional_model = {};
    std::optional<std::string> voice_listener_model = {};
    std::optional<std::string> voice_maker_model = {};

    bool HasModel() const {
      return model || additional_model || voice_listener_model || voice_maker_model;
    }
  };

  // `desired_state_v2` and `missing`: JSON pointers of the fields that have no
  // default. The plane is not valid before they have a value. `library` has
  // the items of models.list. Throws std::out_of_range for an unknown plane
  // mode or model, and std::invalid_argument for a wrong value.
  static nlohmann::json Build(const std::string& plane_mode, const Selection& selection,
                              const nlohmann::json& library);

 private:
  static void SetName(nlohmann::json* state, const std::string& plane_name);
  static void SetModel(nlohmann::json* state, const LibraryModel& model);
  static void AddModel(nlohmann::json* state, const LibraryModel& model);
  static void SetVoiceModel(nlohmann::json* state, const std::string& service,
                            const LibraryModel& model);
};

}  // namespace naim::controller
