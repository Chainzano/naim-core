#include "naim/control/skills/skill_version_input.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <map>
#include <regex>
#include <set>
#include <stdexcept>
#include <vector>

#include "naim/security/crypto_utils.h"

namespace naim::controller {

namespace {

using nlohmann::json;

constexpr std::size_t kSchemaLimit = 65536;
constexpr std::size_t kAuthorFieldLimit = 256;

const std::set<std::string>& Effects() {
  static const std::set<std::string> effects{"none", "read", "write", "network", "device"};
  return effects;
}

// Plane maxima of the limits. The defaults are the same values.
const std::map<std::string, int>& LimitMaxima() {
  static const std::map<std::string, int> limits{{"timeout_ms", kSkillTimeoutMs},
                                                 {"memory_mb", kSkillMemoryMb},
                                                 {"output_kb", kSkillOutputKb},
                                                 {"ctx_calls", kSkillCtxCalls}};
  return limits;
}

[[noreturn]] void Invalid(const std::string& message) {
  throw std::invalid_argument(message);
}

std::string RequiredText(const json& payload, const char* key) {
  if (!payload.contains(key) || !payload.at(key).is_string() ||
      payload.at(key).get_ref<const std::string&>().empty()) {
    Invalid(std::string(key) + " must be a non-empty string");
  }
  return payload.at(key).get<std::string>();
}

std::string LowerAscii(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char character) { return std::tolower(character); });
  return value;
}

// A program usage text has four sections. Each section is a heading line
// with one of the given names, in Russian or in English. Only ASCII letters
// change case, so the Russian names are listed in both forms.
void RequireUsageSections(const std::string& usage) {
  const std::array<std::pair<const char*, std::vector<std::string>>, 4> sections{{
      {"\"## When to use\" (or \"## Когда применять\")",
       {"Когда применять", "когда применять", "when to use"}},
      {"\"## Arguments\" (or \"## Аргументы\")", {"Аргументы", "аргументы", "arguments"}},
      {"\"## Result\" (or \"## Результат\")", {"Результат", "результат", "result"}},
      {"\"## Limits\" (or \"## Ограничения\")", {"Ограничения", "ограничения", "limits"}},
  }};
  std::vector<std::string> headings;
  std::size_t start = 0;
  while (start <= usage.size()) {
    const auto end = usage.find('\n', start);
    auto line = usage.substr(start, end == std::string::npos ? std::string::npos : end - start);
    const auto first = line.find_first_not_of(" \t");
    if (first != std::string::npos && line[first] == '#') {
      const auto text = line.find_first_not_of("# \t", first);
      if (text != std::string::npos) headings.push_back(LowerAscii(line.substr(text)));
    }
    if (end == std::string::npos) break;
    start = end + 1;
  }
  for (const auto& [label, names] : sections) {
    const bool found = std::any_of(headings.begin(), headings.end(), [&](const auto& heading) {
      return std::any_of(names.begin(), names.end(), [&](const auto& name) {
        return heading.rfind(name, 0) == 0;
      });
    });
    if (!found) Invalid("usage needs the Markdown heading line " + std::string(label));
  }
}

// Cuts UTF-8 text to at most `limit` bytes on a character boundary.
std::string Utf8Prefix(const std::string& text, std::size_t limit) {
  if (text.size() <= limit) return text;
  auto size = limit;
  while (size > 0 && (static_cast<unsigned char>(text[size]) & 0xC0) == 0x80) --size;
  return text.substr(0, size);
}

void CheckSkillReferences(const json& schema) {
  if (schema.is_object()) {
    for (const auto& [key, value] : schema.items()) {
      if ((key == "$ref" || key == "$dynamicRef" || key == "$recursiveRef") &&
          (!value.is_string() || !value.get_ref<const std::string&>().starts_with("#"))) {
        Invalid("Skill schema references must stay within the document");
      }
      CheckSkillReferences(value);
    }
  } else if (schema.is_array()) {
    for (const auto& value : schema) CheckSkillReferences(value);
  }
}

std::string SchemaText(const json& payload, const char* key) {
  if (!payload.contains(key) || !payload.at(key).is_object() ||
      payload.at(key).value("type", "") != "object") {
    Invalid(std::string(key) + " must be a JSON Schema object with type object");
  }
  auto text = payload.at(key).dump();
  if (text.size() > kSchemaLimit) Invalid(std::string(key) + " exceeds 64 KB");
  CheckSkillReferences(payload.at(key));
  return text;
}

std::vector<std::string> EffectList(const json& payload) {
  if (!payload.contains("effects") || !payload.at("effects").is_array() ||
      payload.at("effects").empty()) {
    Invalid("effects must be a non-empty array");
  }
  std::set<std::string> effects;
  for (const auto& item : payload.at("effects")) {
    if (!item.is_string() || !Effects().contains(item.get<std::string>())) {
      Invalid("effects must be none, read, write, network or device");
    }
    effects.insert(item.get<std::string>());
  }
  if (effects.contains("none") && effects.size() > 1) {
    Invalid("the effect none cannot be combined with other effects");
  }
  return {effects.begin(), effects.end()};
}

std::vector<std::string> CtxGroupList(const json& payload) {
  if (!payload.contains("ctxGroups") || !payload.at("ctxGroups").is_array()) {
    Invalid("ctxGroups must be an array of files, devices, ui, knowledge or http");
  }
  std::set<std::string> groups;
  for (const auto& item : payload.at("ctxGroups")) {
    if (!item.is_string() || !IsSkillCtxGroup(item.get<std::string>())) {
      Invalid("ctxGroups must be files, devices, ui, knowledge or http");
    }
    if (!groups.insert(item.get<std::string>()).second) Invalid("ctxGroups items repeat");
  }
  return {groups.begin(), groups.end()};
}

std::string LimitsText(const json& payload) {
  json limits = json::object();
  for (const auto& [name, maximum] : LimitMaxima()) limits[name] = maximum;
  if (payload.contains("limits") && !payload.at("limits").is_null()) {
    if (!payload.at("limits").is_object()) Invalid("limits must be an object");
    for (const auto& [name, value] : payload.at("limits").items()) {
      const auto maximum = LimitMaxima().find(name);
      if (maximum == LimitMaxima().end()) Invalid("unknown limit " + name);
      if (!value.is_number_integer() || value.get<long long>() <= 0 ||
          value.get<long long>() > maximum->second) {
        Invalid("limit " + name + " must be 1 to " + std::to_string(maximum->second));
      }
      limits[name] = value.get<int>();
    }
  }
  return limits.dump();
}

// The public GET templates of a program: [{method, url, args}]. A URL is
// https with an exact host; {name} fills one whole path part or query value.
// The outbound broker checks each read against the signed copy of this list.
std::string EgressText(const json& payload, const std::vector<std::string>& effects,
                       const std::vector<std::string>& ctx_groups) {
  const bool http = std::find(ctx_groups.begin(), ctx_groups.end(), "http") != ctx_groups.end();
  if (!payload.contains("egress") || payload.at("egress").is_null()) {
    if (http) {
      Invalid("a program in the http group declares egress: the public GET URL templates "
              "that it reads, for example [{\"method\": \"GET\", \"url\": "
              "\"https://wttr.in/{place}?format=j1\", \"args\": {\"place\": {\"maxChars\": 100}}}]");
    }
    return "[]";
  }
  const auto& egress = payload.at("egress");
  if (!egress.is_array() || egress.empty() || egress.size() > 4) {
    Invalid("egress must be an array of 1 to 4 templates");
  }
  if (!http || std::find(effects.begin(), effects.end(), "network") == effects.end()) {
    Invalid("egress needs the effect network and the ctx group http");
  }
  static const std::regex place("\\{([a-z][a-z0-9_]{0,31})\\}");
  static const std::regex host("^[a-z0-9](?:[a-z0-9.-]*[a-z0-9])?\\.[a-z0-9.-]*[a-z0-9]$");
  for (const auto& item : egress) {
    if (!item.is_object() || item.size() != 3 || !item.contains("method") ||
        item.at("method") != "GET" || !item.contains("url") || !item.at("url").is_string() ||
        !item.contains("args") || !item.at("args").is_object() || item.at("args").empty() ||
        item.at("args").size() > 8) {
      Invalid("an egress template is {method: GET, url, args} with 1 to 8 args");
    }
    const auto url = item.at("url").get<std::string>();
    constexpr std::string_view kScheme = "https://";
    if (url.size() > 1024 || !url.starts_with(kScheme) ||
        url.find_first_of("#@\\ \t\r\n") != std::string::npos) {
      Invalid("an egress URL is https, at most 1024 bytes, without #, @ or spaces");
    }
    const auto host_end = url.find_first_of("/?", kScheme.size());
    const auto host_text = url.substr(kScheme.size(), host_end == std::string::npos
                                                          ? std::string::npos
                                                          : host_end - kScheme.size());
    if (!std::regex_match(host_text, host)) Invalid("an egress URL names an exact lowercase host");
    std::set<std::string> used;
    const auto rest = host_end == std::string::npos ? std::string() : url.substr(host_end);
    for (auto it = std::sregex_iterator(rest.begin(), rest.end(), place); it != std::sregex_iterator();
         ++it) {
      const auto at = static_cast<std::size_t>(it->position());
      const auto end = at + it->length();
      const auto before = at == 0 ? '/' : rest[at - 1];
      const auto after = end == rest.size() ? '/' : rest[end];
      if ((before != '/' && before != '=') || (after != '/' && after != '&' && after != '?') ||
          !used.insert((*it)[1].str()).second) {
        Invalid("an egress place fills one whole path part or query value, once");
      }
    }
    std::set<std::string> declared;
    for (const auto& [name, limit] : item.at("args").items()) {
      if (!limit.is_object() || limit.size() != 1 || !limit.contains("maxChars") ||
          !limit.at("maxChars").is_number_integer() || limit.at("maxChars").get<int>() < 1 ||
          limit.at("maxChars").get<int>() > 200) {
        Invalid("an egress arg is {maxChars: 1 to 200}");
      }
      declared.insert(name);
    }
    if (declared != used) Invalid("the egress args name exactly the places of the URL");
    if (std::count(rest.begin(), rest.end(), '{') != static_cast<long>(used.size()) ||
        std::count(rest.begin(), rest.end(), '}') != static_cast<long>(used.size())) {
      Invalid("an egress URL has braces only around its places");
    }
  }
  return egress.dump();
}

bool ValidPathPart(const std::string& part) {
  static const std::regex pattern("^[A-Za-z0-9_.-]{1,100}$");
  return part != "." && part != ".." && std::regex_match(part, pattern);
}

std::string PackagePath(const json& value) {
  if (!value.is_string() || value.get_ref<const std::string&>().size() > 200) {
    Invalid("package file paths must be strings of at most 200 characters");
  }
  const auto path = value.get<std::string>();
  std::size_t start = 0;
  while (true) {
    const auto end = path.find('/', start);
    if (!ValidPathPart(path.substr(start, end == std::string::npos ? std::string::npos
                                                                   : end - start))) {
      Invalid("invalid package file path " + path);
    }
    if (end == std::string::npos) break;
    start = end + 1;
  }
  return path;
}

void ParsePackage(const json& payload, const std::string& entrypoint, ParsedSkillVersion& parsed) {
  if (!payload.contains("package") || !payload.at("package").is_object() ||
      !payload.at("package").contains("files") || !payload.at("package").at("files").is_array()) {
    Invalid("package.files must be an array");
  }
  const auto& files = payload.at("package").at("files");
  if (files.empty() || files.size() > kPackageFileLimit) {
    Invalid("a package has 1 to 200 files");
  }
  std::map<std::string, std::vector<unsigned char>> contents;
  std::size_t total = 0;
  for (const auto& file : files) {
    if (!file.is_object()) Invalid("package files must be objects");
    const auto path = PackagePath(file.contains("path") ? file.at("path") : json());
    if (!file.contains("contentBase64") || !file.at("contentBase64").is_string()) {
      Invalid("package file " + path + " needs contentBase64");
    }
    const auto& encoded = file.at("contentBase64").get_ref<const std::string&>();
    // Check the size before decoding: base64 has 3 bytes in 4 characters.
    if (total + encoded.size() / 4 * 3 > kPackageLimit + 2) {
      Invalid("the package exceeds 1 MB");
    }
    std::vector<unsigned char> bytes;
    try {
      bytes = naim::DecodeBytesBase64(encoded);
    } catch (const std::exception&) {
      Invalid("package file " + path + " has invalid base64 content");
    }
    total += bytes.size();
    if (total > kPackageLimit) Invalid("the package exceeds 1 MB");
    if (!contents.emplace(path, std::move(bytes)).second) {
      Invalid("package file path " + path + " repeats");
    }
  }
  const auto module = entrypoint.substr(0, entrypoint.find(':')) + ".py";
  if (!contents.contains(module)) Invalid("the package has no entrypoint module " + module);
  json blob_files = json::array();
  for (const auto& [path, bytes] : contents) {
    const std::string text(bytes.begin(), bytes.end());
    parsed.record.package_files.push_back(
        {path, naim::ComputeSha256Hex(text), static_cast<std::int64_t>(bytes.size())});
    blob_files.push_back({{"path", path}, {"contentBase64", naim::EncodeBytesBase64(bytes)}});
  }
  // The blob is canonical: files sorted by path, keys in a fixed order.
  const auto blob = json{{"files", blob_files}}.dump();
  parsed.record.package_sha256 = naim::ComputeSha256Hex(blob);
  parsed.package = naim::SkillPackageBlob{parsed.record.package_sha256, blob};
}

std::string AuthorText(const json& payload) {
  json author = json::object();
  if (payload.contains("author") && !payload.at("author").is_null()) {
    if (!payload.at("author").is_object()) Invalid("author must be an object");
    for (const auto& [name, value] : payload.at("author").items()) {
      // plane, owner and jobId name the plane, the request owner and the
      // background job of a version that a model created.
      if (name != "model" && name != "session" && name != "createdIn" && name != "plane" &&
          name != "owner" && name != "jobId") {
        Invalid("unknown author field " + name);
      }
      if (!value.is_string() || value.get_ref<const std::string&>().size() > kAuthorFieldLimit) {
        Invalid("author." + name + " must be a string of at most 256 bytes");
      }
      author[name] = value;
    }
  }
  // cascade, seed and migration versions come only from the controller.
  static const std::set<std::string> created_in{"session", "reply", "background", "operator"};
  const auto value = author.value("createdIn", "operator");
  if (!created_in.contains(value)) {
    Invalid("author.createdIn must be session, reply, background or operator");
  }
  author["createdIn"] = value;
  return author.dump();
}

json ParseObject(const std::string& text) {
  const auto value = json::parse(text.empty() ? "{}" : text, nullptr, false);
  return value.is_discarded() ? json::object() : value;
}

}  // namespace

const SkillOperation* FindSkillOperation(const std::string& name) {
  for (const auto& operation : kSkillOperations) {
    if (name == operation.name) return &operation;
  }
  return nullptr;
}

bool IsSkillCtxGroup(const std::string& group) {
  return IsDeviceCtxGroup(group) || group == "knowledge" || group == "http" ||
         group == "service";
}

bool IsDeviceCtxGroup(const std::string& group) {
  return group == "files" || group == "devices" || group == "ui";
}

bool IsProgramSkillId(const std::string& skill_id) {
  static const std::regex pattern("^[a-z][a-z0-9-]{0,63}$");
  return std::regex_match(skill_id, pattern);
}

ParsedSkillVersion ParseSkillVersionInput(const json& payload, const std::string& skill_id,
                                          int version, const std::string& created_at) {
  if (!payload.is_object()) Invalid("request body must be a JSON object");
  ParsedSkillVersion parsed;
  auto& record = parsed.record;
  record.skill_id = skill_id;
  record.version = version;
  record.kind = RequiredText(payload, "kind");
  record.usage = RequiredText(payload, "usage");
  record.author_json = AuthorText(payload);
  record.review_status = "draft";
  record.created_at = created_at;
  static const std::set<std::string> instructions_fields{"kind", "usage", "author"};
  static const std::set<std::string> program_fields{
      "kind",   "usage",     "extends", "entrypoint", "inputSchema", "outputSchema",
      "effects", "ctxGroups", "limits", "package",   "author",  "egress"};
  if (record.kind == "instructions") {
    for (const auto& [name, value] : payload.items()) {
      if (!instructions_fields.contains(name)) Invalid("instructions versions have no " + name);
    }
    if (record.usage.size() > kInstructionsUsageLimit) Invalid("usage exceeds 64 KB");
    return parsed;
  }
  if (record.kind != "program") Invalid("kind must be program or instructions");
  for (const auto& [name, value] : payload.items()) {
    if (!program_fields.contains(name)) Invalid("program versions have no " + name);
  }
  if (!IsProgramSkillId(skill_id)) {
    Invalid("a program skill ID uses a-z, 0-9 and '-', starts with a letter and has at most "
            "64 characters");
  }
  if (record.usage.size() > kProgramUsageLimit) Invalid("usage exceeds 4 KB");
  RequireUsageSections(record.usage);
  static const std::regex entrypoint("^[A-Za-z_][A-Za-z0-9_]*:[A-Za-z_][A-Za-z0-9_]*$");
  record.entrypoint = RequiredText(payload, "entrypoint");
  if (!std::regex_match(record.entrypoint, entrypoint)) Invalid("entrypoint must be module:Class");
  if (payload.contains("extends") && !payload.at("extends").is_null()) {
    const auto& extends = payload.at("extends");
    if (!extends.is_object() || !extends.contains("skillId") ||
        !extends.at("skillId").is_string() || !extends.contains("version") ||
        !extends.at("version").is_number_integer() || extends.at("version").get<int>() <= 0) {
      Invalid("extends must be {skillId, version}");
    }
    record.extends = naim::SkillVersionRef{extends.at("skillId").get<std::string>(),
                                           extends.at("version").get<int>()};
  }
  record.runtime_json =
      json{{"python", kSkillRuntimePython}, {"libraries", kSkillRuntimeLibraries}}.dump();
  record.input_schema_json = SchemaText(payload, "inputSchema");
  record.output_schema_json = SchemaText(payload, "outputSchema");
  record.effects = EffectList(payload);
  record.ctx_groups = CtxGroupList(payload);
  record.limits_json = LimitsText(payload);
  record.egress_json = EgressText(payload, record.effects, record.ctx_groups.value());
  ParsePackage(payload, record.entrypoint, parsed);
  return parsed;
}

json SkillVersionJson(const naim::SkillVersionRecord& version) {
  json files = json::array();
  for (const auto& file : version.package_files) {
    files.push_back({{"path", file.path}, {"sha256", file.sha256}, {"size", file.size}});
  }
  json result{
      {"skillId", version.skill_id},
      {"version", version.version},
      {"kind", version.kind},
      {"usage", version.usage},
      {"author", ParseObject(version.author_json)},
      {"review",
       {{"status", version.review_status},
        {"checks", version.review_checks},
        {"reason", version.review_reason},
        {"problems", ParseObject(version.review_problems_json.empty()
                                     ? "[]"
                                     : version.review_problems_json)}}},
      {"createdAt", version.created_at},
      {"reviewedAt", version.reviewed_at},
  };
  if (version.kind == "instructions") return result;
  result["extends"] = version.extends
                          ? json{{"skillId", version.extends->skill_id},
                                 {"version", version.extends->version}}
                          : json(nullptr);
  result["entrypoint"] = version.entrypoint;
  result["runtime"] = ParseObject(version.runtime_json);
  result["inputSchema"] = ParseObject(version.input_schema_json);
  result["outputSchema"] = ParseObject(version.output_schema_json);
  result["effects"] = version.effects;
  result["ctxGroups"] = version.ctx_groups ? json(*version.ctx_groups) : json(nullptr);
  result["limits"] = ParseObject(version.limits_json);
  result["egress"] = json::parse(version.egress_json, nullptr, false).is_discarded()
                         ? json::array()
                         : json::parse(version.egress_json);
  result["package"] = {{"files", files}, {"sha256", version.package_sha256}};
  result["tests"] = ParseObject(version.tests_json);
  return result;
}

std::string UsageSummary(const std::string& usage) {
  std::size_t start = 0;
  while (start < usage.size()) {
    const auto end = usage.find('\n', start);
    auto line = usage.substr(start, end == std::string::npos ? std::string::npos : end - start);
    const auto first = line.find_first_not_of("# \t\r");
    if (first != std::string::npos) {
      line = line.substr(first);
      return Utf8Prefix(line.substr(0, line.find_last_not_of(" \t\r") + 1), 300);
    }
    if (end == std::string::npos) break;
    start = end + 1;
  }
  return "";
}

}  // namespace naim::controller
