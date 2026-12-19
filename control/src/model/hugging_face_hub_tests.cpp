#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/control/model/hugging_face_download.h"
#include "naim/control/model/hugging_face_hub.h"

namespace {

using naim::HttpResponse;
using naim::controller::HuggingFaceDownload;
using naim::controller::HuggingFaceHub;
using naim::controller::ServiceOutcome;
using nlohmann::json;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("hugging_face_hub_tests: " + message);
  }
}

// A Hub that gives its answers in order and records the paths.
struct FakeHub {
  std::vector<HttpResponse> answers;
  std::vector<std::string> paths;

  HuggingFaceHub Service() {
    return HuggingFaceHub([this](const std::string& path) {
      paths.push_back(path);
      Expect(paths.size() <= answers.size(), "a request too many: " + path);
      return answers.at(paths.size() - 1);
    });
  }
};

HttpResponse Answer(int status, const std::string& body, const std::string& location = "") {
  HttpResponse answer;
  answer.status_code = status;
  answer.body = body;
  if (!location.empty()) {
    answer.headers["location"] = location;
  }
  return answer;
}

void TestRepository() {
  FakeHub hub;
  hub.answers = {Answer(200, R"({"sha":"abc","gated":"manual","private":false,"siblings":[
    {"rfilename":"README.md"},
    {"rfilename":"dir/model-Q4_K_M.gguf","size":4},
    {"rfilename":"model-BF16-00001-of-00002.gguf","size":8},
    {"rfilename":"model-BF16-00002-of-00002.gguf","size":8},
    {"rfilename":"mmproj-model-f16.gguf","size":1},
    {"rfilename":"Model.iq3_xs.GGUF","size":5000000000},
    {"rfilename":"a-fp16.gguf","size":-2},
    {"rfilename":7}, "text"]})")};
  const auto result = hub.Service().Inspect({{"source_repo", "Qwen/Qwen3-8B.v2"}});
  Expect(hub.paths == std::vector<std::string>{"/api/models/Qwen/Qwen3-8B.v2?blobs=true"},
         "the path of the main revision is wrong");
  const auto& payload = result.payload;
  Expect(result.outcome == ServiceOutcome::Ok && payload.at("found") == true &&
             payload.at("gated") == "manual" && payload.at("private") == false &&
             payload.at("sha") == "abc" && payload.at("source_revision") == "main",
         "the facts of the repository are wrong: " + payload.dump());
  Expect(payload.at("files").size() == 7 &&
             payload.at("files").at(0) == json({{"path", "README.md"}, {"size_bytes", 0}}),
         "the files are wrong: " + payload.at("files").dump());
  // The letter case does not change the order.
  auto variants = payload.at("variants");
  for (auto& variant : variants) {
    variant.erase("download");
  }
  const json expected = json::parse(R"([
    {"name":"a-fp16.gguf","quantization":"a-fp16","size_bytes":0,"files":["a-fp16.gguf"]},
    {"name":"model-BF16.gguf","quantization":"BF16","size_bytes":16,
     "files":["model-BF16-00001-of-00002.gguf","model-BF16-00002-of-00002.gguf"]},
    {"name":"Model.iq3_xs.GGUF","quantization":"IQ3_XS","size_bytes":5000000000,
     "files":["Model.iq3_xs.GGUF"]},
    {"name":"dir/model-Q4_K_M.gguf","quantization":"Q4_K_M","size_bytes":4,
     "files":["dir/model-Q4_K_M.gguf"]}])");
  Expect(variants == expected, "the variants are wrong: " + variants.dump());
  Expect(payload.at("download") == json{{"source_type", "huggingface_repo"},
                                        {"source_repo", "Qwen/Qwen3-8B.v2"},
                                        {"source_revision", "main"},
                                        {"format", "model-directory"},
                                        {"model_id", "Qwen3-8B.v2"},
                                        {"target_subdir", "Qwen/Qwen3-8B.v2"}},
         "the download of the repository is wrong: " + payload.at("download").dump());
  const std::string base = "https://huggingface.co/Qwen/Qwen3-8B.v2/resolve/main/";
  Expect(payload.at("variants").at(1).at("download") ==
             json{{"source_urls", {base + "model-BF16-00001-of-00002.gguf",
                                   base + "model-BF16-00002-of-00002.gguf"}},
                  {"format", "gguf"},
                  {"model_id", "Qwen3-8B.v2-BF16"},
                  {"target_subdir", "Qwen/Qwen3-8B.v2/BF16"}},
         "the download of a variant is wrong");
  Expect(HuggingFaceDownload("a/b", "x/y").Variant("Q8_0", {"dir/a (1)%.gguf"}).at("source_urls") ==
             json{"https://huggingface.co/a/b/resolve/x%2Fy/dir/a%20(1)%25.gguf"},
         "the address of a file is wrong");
}

// The Hub or the owner of a repository can send any value.
void TestWrongValues() {
  std::string hostile;
  for (int part = 0; part < 335; ++part) {
    hostile += "_Q1";
  }
  json siblings = json::array({{{"rfilename", std::string(1100, 'a') + ".gguf"}},
                               {{"rfilename", "x-Q4_0.gguf"}, {"size", "large"}},
                               {{"rfilename", "y-Q4_0.gguf"}, {"size", 1.5}}});
  for (int file = 0; file < 2000; ++file) {
    siblings.push_back({{"rfilename", hostile + "-.gguf"}});
  }
  FakeHub hub{{Answer(200, json{{"siblings", siblings},
                                {"sha", 7},
                                {"gated", json::array()},
                                {"private", "yes"}}.dump()),
               Answer(200, R"({"siblings":"none"})")},
              {}};
  const auto service = hub.Service();
  const auto payload = service.Inspect({{"source_repo", "a/b"}}).payload;
  Expect(payload.at("found") == true && payload.at("sha") == "" && payload.at("gated") == false &&
             payload.at("private") == false && payload.at("files").size() == 2003,
         "wrong values of the Hub are not ignored");
  const auto& variants = payload.at("variants");
  Expect(variants.size() == 3 && variants.at(1).at("name") == "x-Q4_0.gguf" &&
             variants.at(2).at("name") == "y-Q4_0.gguf" && variants.at(2).at("size_bytes") == 0,
         "two files with one quantization, or a name that is too long");
  Expect(service.Inspect({{"source_repo", "a/b"}}).outcome == ServiceOutcome::Ok,
         "a list of files with a wrong type");
}

void TestRevisionAndRename() {
  FakeHub hub;
  hub.answers = {Answer(307, "", "/api/models/new/name/revision/refs%2Fpr%2F1?blobs=true"),
                 Answer(200, "{}")};
  const auto result =
      hub.Service().Inspect({{"source_repo", "old/name"}, {"source_revision", "refs/pr/1"}});
  Expect(result.payload.value("found", false) &&
             hub.paths == std::vector<std::string>{
                              "/api/models/old/name/revision/refs%2Fpr%2F1?blobs=true",
                              "/api/models/new/name/revision/refs%2Fpr%2F1?blobs=true"},
         "the new name of a repository was not read");
  // One redirect only, and only to the model routes.
  hub = {{Answer(307, "", "/api/models/b/b"), Answer(307, "", "/api/models/a/a")}, {}};
  Expect(hub.Service().Inspect({{"source_repo", "a/a"}}).outcome == ServiceOutcome::Conflict &&
             hub.paths.size() == 2,
         "a redirect loop");
  hub = {{Answer(302, "", "/login")}, {}};
  Expect(hub.Service().Inspect({{"source_repo", "a/a"}}).outcome == ServiceOutcome::Conflict &&
             hub.paths.size() == 1,
         "a redirect to another page was read");
}

void TestNoRepository() {
  for (const int status : {401, 404}) {
    FakeHub hub{{Answer(status, "{}")}, {}};
    const auto result = hub.Service().Inspect({{"source_repo", "a/none"}});
    Expect(result.outcome == ServiceOutcome::Ok && result.payload.at("found") == false &&
               result.payload.at("files").empty() && !result.payload.contains("download"),
           "an absent repository is an answer, not an error");
  }
  for (const auto& answer : {Answer(500, ""), Answer(429, "{}"), Answer(200, "<html>"),
                             Answer(200, "[]")}) {
    FakeHub hub{{answer}, {}};
    const auto result = hub.Service().Inspect({{"source_repo", "a/b"}});
    Expect(result.outcome == ServiceOutcome::Conflict &&
               result.payload.at("status") == "huggingface_unavailable" &&
               !result.payload.at("message").get<std::string>().empty(),
           "a wrong answer of the Hub");
  }
  const HuggingFaceHub closed([](const std::string&) -> HttpResponse {
    throw std::runtime_error("no route to the Hub");
  });
  Expect(closed.Inspect({{"source_repo", "a/b"}}).payload.at("message") == "no route to the Hub",
         "the reason of a failed request is absent");
}

void TestWrongRequest() {
  FakeHub hub;
  const std::string owner(97, 'a');
  for (const auto& body : std::vector<json>{
           json::object(), json::array(), {{"source_repo", 7}}, {{"source_repo", "name"}},
           {{"source_repo", "a/b/c"}}, {{"source_repo", "../b"}}, {{"source_repo", "a/.."}},
           {{"source_repo", "a/b?x=1"}}, {{"source_repo", "a/b#c"}}, {{"source_repo", "a/b c"}},
           {{"source_repo", "https://example.org/a/b"}}, {{"source_repo", "a/b\n"}},
           {{"source_repo", owner + "/b"}},
           {{"source_repo", "a/b"}, {"source_revision", ""}},
           {{"source_repo", "a/b"}, {"source_revision", ".."}},
           {{"source_repo", "a/b"}, {"source_revision", 1}},
           {{"source_repo", "a/b"}, {"source_revision", "a\nb"}},
           {{"source_repo", "a/b"}, {"source_revision", std::string(201, 'a')}}}) {
    const auto result = hub.Service().Inspect(body);
    Expect(result.outcome == ServiceOutcome::InvalidRequest && hub.paths.empty(),
           "a wrong request was sent: " + body.dump());
  }
}

}  // namespace

int hugging_face_hub_tests() {
  TestRepository();
  TestWrongValues();
  TestRevisionAndRename();
  TestNoRepository();
  TestWrongRequest();
  std::cout << "hugging_face_hub_tests passed\n";
  return 0;
}
