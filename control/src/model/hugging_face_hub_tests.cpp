#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/control/model/hugging_face_hub.h"

namespace {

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
    {"rfilename":"plain.gguf","size":-2},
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
  const json expected = json::parse(R"([
    {"name":"model-BF16.gguf","quantization":"BF16","size_bytes":16,
     "files":["model-BF16-00001-of-00002.gguf","model-BF16-00002-of-00002.gguf"]},
    {"name":"Model.iq3_xs.GGUF","quantization":"IQ3_XS","size_bytes":5000000000,
     "files":["Model.iq3_xs.GGUF"]},
    {"name":"dir/model-Q4_K_M.gguf","quantization":"Q4_K_M","size_bytes":4,
     "files":["dir/model-Q4_K_M.gguf"]},
    {"name":"plain.gguf","quantization":"plain","size_bytes":0,"files":["plain.gguf"]}])");
  Expect(payload.at("variants") == expected,
         "the variants are wrong: " + payload.at("variants").dump());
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
  // One redirect only, and only to another repository.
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
               result.payload.at("files").empty(),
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
  TestRevisionAndRename();
  TestNoRepository();
  TestWrongRequest();
  std::cout << "hugging_face_hub_tests passed\n";
  return 0;
}
