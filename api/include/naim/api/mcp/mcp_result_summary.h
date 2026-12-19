#pragma once

#include <initializer_list>
#include <nlohmann/json.hpp>
#include <string>

namespace naim::controller {

// Makes the result of an operation short for a model. The option "detail"
// keeps the complete items, and the option "type" selects one type.
class McpResultSummary final {
 public:
  static void Apply(const std::string& operation, const nlohmann::json& options,
                    nlohmann::json& result);

 private:
  using Json = nlohmann::json;
  using Fields = std::initializer_list<const char*>;

  static Json Select(const Json& item, Fields fields);
  // Each item of the list `name` keeps only the fields.
  static void SelectInList(Json& result, const char* name, Fields fields);
  static void KeepType(Json& items, const char* field, const Json& options);
  static void KeepDatasets(Json& result);
  static void ShortenCatalog(const std::string& operation, Json& result);
  static void ShortenResources(Json& result);
  static Json ShortResource(const Json& item);
  static void ShortenPlans(Json& items);
  static void ShortenRun(Json& run);
  static Json ShortStage(const Json& stage);
  static void ShortenResults(Json& results);
};

}  // namespace naim::controller
