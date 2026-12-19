#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <regex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <nlohmann/json-schema.hpp>
#include <nlohmann/json.hpp>

#include "naim/control/plane/plane_schema.h"
#include "naim/control/plane/plane_template.h"
#include "naim/state/desired_state_v2_renderer.h"
#include "naim/state/state_json.h"

// The schema is data for editors and the server checks a plane with its own
// code. These tests change each field of complete planes and compare the two
// answers in both directions.
namespace {

using naim::controller::PlaneSchema;
using naim::controller::PlaneTemplate;
using nlohmann::json;
using Pointer = json::json_pointer;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  Expect(file.good(), "cannot read " + path.string());
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

// The sources that read desired state v2.
std::string ServerSource() {
  std::string text;
  for (const auto* name : {"desired_state_v2_validator.cpp", "desired_state_v2_renderer.cpp",
                           "state_json_settings_codecs.cpp"}) {
    text += ReadFile(std::filesystem::path(NAIM_SOURCE_DIR) / "common/src/state" / name);
  }
  return text;
}

// Empty when the server accepts the plane. `rendered` gets the result.
std::string ServerRefusal(const json& plane, std::string* rendered = nullptr) {
  try {
    auto state = naim::DesiredStateV2Renderer::Render(plane);
    // A copy of `models`, not a result.
    state.model_members_json.clear();
    if (rendered != nullptr) {
      *rendered = naim::SerializeDesiredStateJson(state);
    }
    return {};
  } catch (const std::exception& error) {
    return error.what();
  }
}

std::string SchemaRefusal(const json& plane) {
  struct Errors final : nlohmann::json_schema::basic_error_handler {
    void error(const Pointer& pointer, const json& instance, const std::string& text) override {
      basic_error_handler::error(pointer, instance, text);
      if (message.empty()) {
        message = pointer.to_string() + ": " + text;
      }
    }
    std::string message;
  } errors;
  static const nlohmann::json_schema::json_validator validator(PlaneSchema::Document());
  validator.validate(plane, errors);
  return errors.message;
}

std::string TestFile(const std::string& name) {
  return std::string(NAIM_SOURCE_DIR) + "/control/src/plane/plane_schema_" + name + ".json";
}

std::vector<json> PlanesWithAllFields() { return json::parse(ReadFile(TestFile("planes"))); }

void Walk(const json& value, const Pointer& at, std::vector<Pointer>* pointers) {
  pointers->push_back(at);
  if (value.is_object()) {
    for (const auto& [key, child] : value.items()) {
      Walk(child, at / key, pointers);
    }
  } else if (value.is_array()) {
    for (std::size_t index = 0; index < value.size(); ++index) {
      Walk(value[index], at / index, pointers);
    }
  }
}

// A value of a plane and the place in the schema that describes it.
struct Described final {
  Pointer value;
  Pointer schema;
};

void Describe(const json& value, const Pointer& at, Pointer schema_at,
              std::vector<Described>* places) {
  const auto& root = PlaneSchema::Document();
  places->push_back({at, schema_at});
  for (const auto& to : {"/anyOf/0/$ref"_json_pointer, "/$ref"_json_pointer}) {
    if (root.at(schema_at).is_object() && root.at(schema_at).contains(to)) {
      schema_at = Pointer(root.at(schema_at).at(to).get<std::string>().substr(1));
      places->push_back({at, schema_at});
    }
  }
  const auto& schema = root.at(schema_at);
  if (value.is_array() && schema.contains("items")) {
    for (std::size_t index = 0; index < value.size(); ++index) {
      Describe(value[index], at / index, schema_at / "items", places);
    }
  } else if (value.is_object()) {
    for (const auto& [key, child] : value.items()) {
      if (schema.value("properties", json::object()).contains(key)) {
        Describe(child, at / key, schema_at / "properties" / key, places);
      } else if (schema.contains("additionalProperties") &&
                 schema.at("additionalProperties").is_object()) {
        Describe(child, at / key, schema_at / "additionalProperties", places);
      }
    }
  }
}

std::vector<Described> Describe(const json& plane) {
  std::vector<Described> places;
  Describe(plane, Pointer(), Pointer(), &places);
  return places;
}

// The values that a changed field gets. The numbers, the words and the field
// names of the server source find what the schema does not know.
struct Candidates final {
  Candidates() {
    for (const auto& plane : PlanesWithAllFields()) {
      for (const auto& place : Describe(plane)) {
        if (!place.value.empty() && !place.schema.empty() &&
            place.schema.parent_pointer().back() == "properties") {
          const auto owner = place.schema.parent_pointer().parent_pointer().to_string();
          samples[owner][place.value.back()].insert(plane.at(place.value));
        }
      }
    }
    const std::string source = ServerSource();
    const std::regex number(R"((?:[<>]=?|,)\s*(\d{1,8})\b)");
    for (std::sregex_iterator it(source.begin(), source.end(), number), end; it != end; ++it) {
      const int value = std::stoi((*it)[1].str());
      numbers.insert({json(value - 1), json(value), json(value + 1)});
    }
    // The source has this limit as 10LL * 60.
    numbers.insert({json(599), json(600)});
    const std::regex word(R"re((?:[!=]=|return|[,{])\s*"([A-Za-z0-9_.:/-]{1,40})")re");
    for (std::sregex_iterator it(source.begin(), source.end(), word), end; it != end; ++it) {
      strings.insert((*it)[1].str());
    }
    const std::regex compared(R"re([!=]=\s*"([A-Za-z0-9_.:/-]{1,40})")re");
    for (std::sregex_iterator it(source.begin(), source.end(), compared), end; it != end; ++it) {
      compared_strings.insert((*it)[1].str());
    }
    const std::regex field(R"re((?:value|contains|at)\(\s*"([a-z0-9_]+)")re");
    for (std::sregex_iterator it(source.begin(), source.end(), field), end; it != end; ++it) {
      fields.insert((*it)[1].str());
    }
  }

  std::set<json> numbers;
  std::set<json> strings;
  // The words that the server compares with one value.
  std::set<json> compared_strings;
  std::set<std::string> fields;
  // The values of the fields of an object of the schema in all planes.
  std::map<std::string, std::map<std::string, std::set<json>>> samples;
};

// Changes the fields of one plane. `known_places` has the places that another
// plane compared with all names and values.
class Comparison final {
 public:
  Comparison(json plane, const Candidates& candidates, std::set<std::string>& known_places)
      : plane_(std::move(plane)), candidates_(candidates), known_places_(known_places) {
    const auto refusal = ServerRefusal(plane_) + SchemaRefusal(plane_);
    Expect(refusal.empty(), plane_.at("plane_name").dump() + " is not valid: " + refusal);
    Walk(plane_, Pointer(), &fields_);
    for (const auto& place : Describe(plane_)) {
      schemas_[place.value.to_string()] = place.schema.to_string();
    }
    kind_ = plane_.value("plane_mode", "llm") + plane_.at("runtime").value("engine", "");
  }

  // Takes the next field until there is none. Several threads call it.
  void Run() {
    for (auto index = next_++; index < fields_.size(); index = next_++) {
      Change(fields_[index]);
    }
  }

  const std::map<std::string, std::string>& differences() const { return differences_; }

 private:
  void Change(const Pointer& at) {
    const auto& value = plane_.at(at);
    for (const auto& other :
         std::vector<json>{nullptr, true, false, json::array(), json::object(),
                           json::array({json::object()}), json{{"unknown", 1}}}) {
      Try(at, other);
    }
    if (value.is_number()) {
      TryAll(at, {-1, 0, 1, 0.5, 1.5, 4000000000LL}, candidates_.numbers, {});
    } else if (value.is_string()) {
      TryAll(at, {"", "x", " ", " x", "X y", "/x", "a=b", "a\nb", "<a", std::string(63, 'a'),
                  std::string(9000, 'a')},
             candidates_.strings, candidates_.compared_strings);
    } else if (value.is_array() && !value.empty()) {
      auto twice = value;
      twice.push_back(value.front());
      Try(at, twice);
    } else if (value.is_object()) {
      Try(at / "unknown_field", 1);
      if (!value.empty()) {
        for (const auto& name : {std::string("X y"), std::string(), std::string("naim_x"),
                                 std::string("0"), std::string(48, 'a'), std::string(49, 'a')}) {
          Try(at / name, value.back());
        }
      }
      const auto samples = candidates_.samples.find(schemas_.at(at.to_string()));
      if (samples != candidates_.samples.end()) {
        AddSamples(at, samples->second);
      }
      if (IsFirst(at)) {
        for (const auto& name : candidates_.fields) {
          if (!value.contains(name)) {
            Try(at / name, json::array({json::object()}));
          }
        }
      }
    }
    if (!at.empty()) {
      Compare(Without(plane_, at), at, "removed");
    }
  }

  // The fields that other planes have at this place.
  void AddSamples(const Pointer& at, const std::map<std::string, std::set<json>>& samples) {
    for (const auto& [name, values] : samples) {
      if (plane_.at(at).contains(name)) {
        continue;
      }
      for (auto value : values) {
        auto changed = plane_;
        changed[at / name] = value;
        Compare(changed, at / name, "added " + value.dump().substr(0, 80));
        if (value.is_boolean()) {
          changed[at / name] = !value.get<bool>();
          Compare(changed, at / name, "added the other value");
        }
      }
    }
  }

  bool IsFirst(const Pointer& at) {
    const auto place = Place(at);
    // The rules of the mode and of the engine are for these fields.
    const bool by_kind = place.starts_with("/runtime") || std::ranges::count(place, '/') < 2;
    const std::lock_guard lock(mutex_);
    return known_places_.insert(by_kind ? kind_ + place : place).second;
  }

  static std::string Place(const Pointer& at) {
    const auto place = std::regex_replace(at.to_string(), std::regex(R"(/\d+)"), "/*");
    // The names that the comparison adds.
    static const std::regex new_node("(/gpu_backend_by_node)/(?!node-a).*");
    return std::regex_replace(place, new_node, "$1/*");
  }

  // A field that takes all the `samples` has no limit and no list of names. Then
  // it gets only the `words`: the server can refuse one of them.
  void TryAll(const Pointer& at, const std::vector<json>& samples, const std::set<json>& more,
              const std::set<json>& words) {
    bool limited = false;
    for (const auto& sample : samples) {
      limited = !Try(at, sample) || limited;
    }
    for (const auto& other : limited && IsFirst(at) ? more : words) {
      // The server makes one instance for each of these.
      if (other.is_string() || other <= 16 ||
          (at.back() != "workers" && at.back() != "replicas")) {
        Try(at, other);
      }
    }
  }

  // True when both accept the plane.
  bool Try(const Pointer& at, const json& value) {
    auto changed = plane_;
    changed[at] = value;
    return Compare(changed, at, value.dump().substr(0, 80), &value);
  }

  static json Without(json plane, const Pointer& at) {
    auto& parent = plane[at.parent_pointer()];
    if (parent.is_object()) {
      parent.erase(at.back());
    } else {
      parent.erase(std::stoul(at.back()));
    }
    return plane;
  }

  // `value` is null for a removed field and for a correct value.
  bool Compare(const json& changed, const Pointer& at, const std::string& what,
               const json* value = nullptr) {
    std::string rendered;
    const auto server = ServerRefusal(changed, &rendered);
    const auto schema = SchemaRefusal(changed);
    if (server.empty() != schema.empty() &&
        (!server.empty() || value == nullptr || at.empty() ||
         !SameWithout(changed, at, rendered))) {
      const auto reason = server.empty() ? "the server accepts " + what
                                         : Reason(server) + (IsWrong(at, value) ? " (value)" : "");
      const std::lock_guard lock(mutex_);
      differences_.emplace(Place(at) + " | " + reason, what);
    }
    return server.empty() && schema.empty();
  }

  // Another type, or a number below 1 for a number above 0. A known rule between
  // fields does not excuse these.
  bool IsWrong(const Pointer& at, const json* value) const {
    if (value == nullptr || !plane_.contains(at)) {
      return false;
    }
    const auto& before = plane_.at(at);
    return before.is_number() ? !value->is_number() || (before > 0 && *value <= 0)
                              : before.type() != value->type();
  }

  // The message without the names from the plane.
  static std::string Reason(const std::string& refusal) {
    auto reason = std::regex_replace(refusal, std::regex("'[^']*'"), "''");
    static const std::regex new_node(R"((gpu_backend_by_node\.)(?!node-a)[^:]*:)");
    reason = std::regex_replace(reason, new_node, "$1*:");
    const auto node = reason.find("worker_nodes[");
    return node == std::string::npos ? reason : reason.substr(0, node) + "worker_nodes";
  }

  // The server takes a wrong value as if the field is not there, or converts a
  // number: the schema is stricter, and the plane does not get the value.
  static bool SameWithout(const json& changed, const Pointer& at, const std::string& rendered) {
    std::string other;
    if (ServerRefusal(Without(changed, at), &other).empty() && other == rendered) {
      return true;
    }
    const auto& value = changed.at(at);
    if (!value.is_boolean() && !value.is_number_float()) {
      return false;
    }
    auto converted = changed;
    converted[at] = value.get<long long>();
    return ServerRefusal(converted, &other).empty() && other == rendered;
  }

  json plane_;
  const Candidates& candidates_;
  std::set<std::string>& known_places_;
  std::vector<Pointer> fields_;
  std::map<std::string, std::string> schemas_;
  std::string kind_;
  std::atomic<std::size_t> next_ = 0;
  std::mutex mutex_;
  std::map<std::string, std::string> differences_;
};

// plane_schema_rules.json has the known differences: rules between fields, which
// planes.validate checks, and values that only the server accepts.
void TestServerAndSchemaAgree() {
  const Candidates candidates;
  Expect(candidates.numbers.size() > 40 && candidates.strings.size() > 100,
         "the limits and the names of the server source are not found");
  std::map<std::string, std::string> found;
  std::set<std::string> known_places;
  for (const auto& plane : PlanesWithAllFields()) {
    Comparison comparison(plane, candidates, known_places);
    {
      std::vector<std::jthread> threads;
      for (unsigned i = 0; i < std::clamp(std::thread::hardware_concurrency(), 1U, 8U); ++i) {
        threads.emplace_back([&comparison] { comparison.Run(); });
      }
    }
    found.insert(comparison.differences().begin(), comparison.differences().end());
  }
  std::string unexpected;
  std::set<std::string> known;
  const auto rules = json::parse(ReadFile(TestFile("rules")));
  for (const auto& [place, reasons] : rules.items()) {
    for (const auto& reason : reasons) {
      known.insert(place + " | " + reason.get<std::string>());
    }
  }
  for (const auto& [difference, value] : found) {
    if (known.erase(difference) == 0) {
      unexpected += "\nnew: " + difference + " <- " + value;
    }
  }
  for (const auto& difference : known) {
    unexpected += "\ngone: " + difference;
  }
  Expect(unexpected.empty(), "the server and the schema disagree:" + unexpected);
}

// The server has one message for these limits and for the order of the two
// numbers, so the comparison above does not show a wrong limit.
void TestLimitsWithAnOrder() {
  const auto check = [](const std::string& field, int low, int high, int from, int to) {
    for (const auto& plane : PlanesWithAllFields()) {
      const bool profile = field == "max_tokens";
      const Pointer at(profile ? "/interaction/profiles/fast/completion_policy"
                               : "/interaction/reasoning");
      if (!plane.contains(at)) {
        continue;
      }
      auto changed = plane;
      changed[at][field] = low;
      changed[at][profile ? "max_total_completion_tokens" : "standard_budget"] = high;
      const bool valid = low >= from && high <= to;
      const auto text = field + " " + std::to_string(low) + ", " + std::to_string(high);
      Expect(ServerRefusal(changed).empty() == valid, "server: " + text);
      Expect(SchemaRefusal(changed).empty() == valid, "schema: " + text);
    }
  };
  for (const auto& [field, from, to] :
       {std::tuple("max_tokens", 1, 1048576), std::tuple("instant_budget", 64, 65536)}) {
    for (const int value : {from - 1, from, to, to + 1}) {
      check(field, value, value, from, to);
    }
    check(field, from, to + 1, from, to);
  }
}

void TestPlanesOfTheRepository() {
  std::size_t planes = 0;
  for (const auto& entry :
       std::filesystem::directory_iterator(std::string(NAIM_SOURCE_DIR) + "/config")) {
    const auto path = entry.path() / "desired-state.v2.json";
    if (std::filesystem::exists(path)) {
      const auto plane = json::parse(ReadFile(path));
      Expect(ServerRefusal(plane).empty() == SchemaRefusal(plane).empty(),
             path.string() + " server: " + ServerRefusal(plane) + " schema: " +
                 SchemaRefusal(plane));
      ++planes;
    }
  }
  Expect(planes > 5, "the planes of config/ are not found");
}

// Each field of the schema is in a plane of the comparison, and each field that
// the server reads is in the schema.
void TestAllFieldsAreCompared() {
  std::set<std::string> used;
  for (const auto& plane : PlanesWithAllFields()) {
    for (const auto& place : Describe(plane)) {
      used.insert(place.schema.to_string());
    }
  }
  std::vector<Pointer> places;
  Walk(PlaneSchema::Document(), Pointer(), &places);
  // The codecs also read the stored state.
  std::set<std::string> names{"model_id", "materialization_mode", "source_url", "source_urls"};
  std::string missing;
  for (const auto& place : places) {
    if (place.empty() || place.parent_pointer().empty() ||
        place.parent_pointer().back() != "properties") {
      continue;
    }
    names.insert(place.back());
    const auto text = place.to_string();
    const bool condition = std::regex_search(text, std::regex("/(if|then|else|allOf|not|oneOf)/"));
    if (!condition && PlaneSchema::Document().at(place) != false && !used.contains(text)) {
      missing += "\nnot in a plane of the comparison: " + text;
    }
  }
  for (const auto& field : Candidates().fields) {
    if (!names.contains(field)) {
      missing += "\nnot in the schema: " + field;
    }
  }
  Expect(missing.empty(), "fields without a comparison:" + missing);
}

// A plane without a field is the same as a plane with the default of the schema.
void TestDefaults() {
  // The web gateway also gets the text of the policy.
  const std::regex policy_text(R"re("NAIM_WEBGATEWAY_POLICY_JSON":\s*"(\\.|[^"\\])*")re");
  std::set<std::string> compared;
  std::set<std::string> defaults;
  std::string wrong;
  for (const auto& plane : PlanesWithAllFields()) {
    for (const auto& place : Describe(plane)) {
      const auto& schema = PlaneSchema::Document().at(place.schema);
      // The controller gives the office section to the office without a change.
      if (!schema.is_object() || !schema.contains("properties") ||
          place.value.to_string().starts_with("/office")) {
        continue;
      }
      for (const auto& [name, field] : schema.at("properties").items()) {
        if (!field.is_object() || !field.contains("default")) {
          continue;
        }
        defaults.insert((place.schema / name).to_string());
        auto without = plane;
        without[place.value].erase(name);
        auto with = without;
        with[place.value][name] = field.at("default");
        std::string expected;
        std::string rendered;
        // Another field of this plane can exclude the default.
        if (!ServerRefusal(without, &expected).empty() ||
            !ServerRefusal(with, &rendered).empty()) {
          continue;
        }
        compared.insert((place.schema / name).to_string());
        if (!SchemaRefusal(with).empty() || std::regex_replace(rendered, policy_text, "") !=
                                                std::regex_replace(expected, policy_text, "")) {
          wrong += "\n" + (place.value / name).to_string() + " " + SchemaRefusal(with);
        }
      }
    }
  }
  for (const auto& name : defaults) {
    if (!compared.contains(name)) {
      wrong += "\nnot compared: " + name;
    }
  }
  Expect(defaults.size() > 80 && wrong.empty(), "the server has another default:" + wrong);
}

// The longest text. The server counts bytes and JSON Schema counts characters,
// so the help names the bytes.
void TestLengths() {
  std::set<std::string> compared;
  for (const auto& plane : PlanesWithAllFields()) {
    for (const auto& place : Describe(plane)) {
      const auto& schema = PlaneSchema::Document().at(place.schema);
      if (!schema.is_object() || !schema.contains("maxLength") ||
          !compared.insert(place.schema.to_string()).second) {
        continue;
      }
      const auto limit = schema.at("maxLength").get<std::size_t>();
      const std::string start =
          schema.value("pattern", std::string()).starts_with("^http") ? "http://" : "";
      auto changed = plane;
      for (const auto size : {limit, limit + 1}) {
        changed[place.value] = start + std::string(size - start.size(), 'a');
        const auto text = place.value.to_string() + " with " + std::to_string(size) + " bytes";
        Expect(ServerRefusal(changed).empty() == (size == limit), "server: " + text);
        Expect(SchemaRefusal(changed).empty() == (size == limit), "schema: " + text);
      }
      auto two_bytes = start;
      while (two_bytes.size() <= limit) {
        two_bytes += "\u00e9";
      }
      changed[place.value] = two_bytes;
      Expect(!ServerRefusal(changed).empty(), "the server counts characters");
      Expect(schema.at("description").get<std::string>().find(std::to_string(limit) + " bytes") !=
                 std::string::npos,
             "the help does not name the bytes of " + place.schema.to_string());
    }
  }
  Expect(compared.size() > 5, "the lengths are not compared");
}

// The highest number of entries: copies of the last entry with other names.
void TestCounts() {
  std::set<std::string> compared;
  for (const auto& plane : PlanesWithAllFields()) {
    for (const auto& place : Describe(plane)) {
      const auto& schema = PlaneSchema::Document().at(place.schema);
      const bool map = schema.is_object() && schema.contains("maxProperties");
      if (!map && !(schema.is_object() && schema.contains("maxItems"))) {
        continue;
      }
      const auto limit = schema.at(map ? "maxProperties" : "maxItems").get<std::size_t>();
      if (plane.at(place.value).empty() || !compared.insert(place.schema.to_string()).second) {
        continue;
      }
      auto changed = plane;
      if (changed.contains("/office/limits"_json_pointer)) {
        changed["office"]["limits"]["max_agents"] = 32;
      }
      auto& entries = changed[place.value];
      const json last = entries.back();
      while (entries.size() <= limit) {
        const auto name = "copy-" + std::to_string(entries.size());
        if (map) {
          entries[name] = last;
        } else {
          entries.push_back(last);
          if (last.contains("name")) {
            entries.back()["name"] = name;
          }
        }
        const auto text = place.value.to_string() + " with " + std::to_string(entries.size());
        const bool valid = entries.size() <= limit;
        Expect(ServerRefusal(changed).empty() == valid,
               "server: " + text + " " + ServerRefusal(changed));
        Expect(SchemaRefusal(changed).empty() == valid,
               "schema: " + text + " " + SchemaRefusal(changed));
      }
    }
  }
  Expect(compared.size() > 6, "the counts are not compared");
}

// A template is valid as soon as its missing fields have a value.
void TestTemplates() {
  const std::map<std::string, json> values{
      {"/model/source/ref", "example/model"},
      {"/model/materialization/source_node_name", "node-a"},
      {"/model/materialization/source_paths", {"/models/example"}}};
  for (const auto& mode :
       PlaneSchema::Document().at("properties").at("plane_mode").at("enum")) {
    const auto plane_template =
        PlaneTemplate::Build(mode.get<std::string>(), PlaneTemplate::Selection{}, json::array());
    const auto& missing = plane_template.at("missing");
    auto plane = plane_template.at("desired_state_v2");
    Expect(plane.at("plane_mode") == mode, "the template has another plane mode");
    for (const auto& field : missing) {
      Expect(!ServerRefusal(plane).empty() && !SchemaRefusal(plane).empty(),
             "the template is valid without " + field.dump());
      const Pointer at(field.get<std::string>());
      Expect(!plane.contains(at), "the template has a value for " + field.dump());
      plane[at] = values.at(field.get<std::string>());
    }
    const auto refusal = ServerRefusal(plane) + SchemaRefusal(plane);
    Expect(refusal.empty(), "the template " + mode.dump() + " is not valid: " + refusal);
  }
}

json LibraryItems() {
  const auto item = [](const std::string& id, const std::string& name, const std::string& path) {
    return json{{"id", id}, {"name", name}, {"path", path}, {"node_name", "storage-a"}};
  };
  auto gguf = item("model-1", "Example-Q8_0.gguf", "/lib/Example-Q8_0-00001-of-00002.gguf");
  gguf["paths"] = {"/lib/Example-Q8_0-00001-of-00002.gguf",
                   "/lib/Example-Q8_0-00002-of-00002.gguf"};
  auto directory = item("model-2", "My Example", "/lib/example");
  directory["format"] = "model-directory";
  directory["quantization"] = "fp8-scales";
  return json::array({gguf, directory, item("model-3", "ggml-large.bin", "/lib/ggml-large.bin"),
                      item("model-4", "Qwen3-TTS", "/lib/qwen3-tts")});
}

// A template with a name, a node and a model is complete and valid.
void TestTemplatesWithModels() {
  const auto build = [](const PlaneTemplate::Selection& selection) {
    const auto result = PlaneTemplate::Build("llm", selection, LibraryItems());
    auto plane = result.at("desired_state_v2");
    // Only a voice service needs one more value: the GPU that it shares.
    const bool voice = selection.voice_listener_model || selection.voice_maker_model;
    Expect(result.at("missing") == (voice ? json{"/worker/gpu_device"} : json::array()),
           "wrong missing fields: " + result.at("missing").dump());
    if (voice) {
      plane["worker"]["gpu_device"] = "0";
    }
    const auto refusal = ServerRefusal(plane) + SchemaRefusal(plane);
    Expect(refusal.empty(), "the template with a model is not valid: " + refusal);
    return plane;
  };
  auto plane = build({.plane_name = "my-plane",
                      .node = "node-b",
                      .model = "model-1",
                      .additional_model = "/lib/example",
                      .voice_listener_model = "model-3",
                      .voice_maker_model = "model-4"});
  Expect(plane.at("plane_name") == "my-plane" &&
             plane.at("placement").at("execution_node") == "node-b" &&
             plane.at("network").at("server_name") == "my-plane.local" &&
             plane.at("model").at("served_model_name") == "my-plane",
         "wrong names: " + plane.dump());
  const auto files = plane.at("model").at("materialization");
  Expect(files.at("source_paths").size() == 2 && files.at("source_format") == "gguf" &&
             files.at("quantization") == "Q8_0" && files.at("source_node_name") == "storage-a" &&
             files.at("writeback").at("target_node_name") == "storage-a" &&
             plane.at("runtime").at("engine") == "llama.cpp",
         "wrong files: " + files.dump());
  Expect(plane.at("models").at(0).at("model").at("served_model_name") == "my-example" &&
             plane.at("features").at("voice_listener").at("model").at("mount_path") ==
                 "/models/whisper/ggml-large.bin" &&
             plane.at("features").at("voice_maker").at("model").at("source").at("node") ==
                 "storage-a" &&
             plane.at("resources").at("voice_module").at("gpu_enabled") == true,
         "wrong other models: " + plane.dump());

  plane = build({.model = "model-2"});
  Expect(plane.at("runtime").at("engine") == "vllm" &&
             plane.at("model").at("materialization").at("desired_output_format") ==
                 "model-directory" &&
             plane.at("model").at("materialization").at("quantization") == "VLLM_FP8_SCALES",
         "a model directory does not use vLLM: " + plane.dump());
}

void TestRefusedTemplates() {
  const auto refused = [](const std::string& mode, const PlaneTemplate::Selection& selection) {
    try {
      (void)PlaneTemplate::Build(mode, selection, LibraryItems());
    } catch (const std::out_of_range&) {
      return 404;
    } catch (const std::invalid_argument&) {
      return 400;
    }
    return 200;
  };
  Expect(refused("other", {}) == 404, "an unknown plane mode has a template");
  Expect(refused("llm", {.model = "model-9"}) == 404, "an unknown model has a template");
  Expect(refused("llm", {.plane_name = "Not A Name"}) == 400, "a wrong name is accepted");
  Expect(refused("llm", {.voice_maker_model = "model-1"}) == 400, "a wrong voice is accepted");
  Expect(refused("compute", {.model = "model-1"}) == 400, "a compute plane has a model");
}

}  // namespace

int plane_schema_tests() {
  TestPlanesOfTheRepository();
  TestTemplates();
  TestTemplatesWithModels();
  TestRefusedTemplates();
  TestAllFieldsAreCompared();
  TestDefaults();
  TestLengths();
  TestCounts();
  TestLimitsWithAnOrder();
  TestServerAndSchemaAgree();
  return 0;
}
