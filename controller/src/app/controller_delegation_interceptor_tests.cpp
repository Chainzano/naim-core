// Unit tests for CommunicationHttpService::TryProxyPlaneCreateRequest — the
// create-plane delegation interceptor. The decision matrix under test:
//   * pair-proxy traffic (x-naim-pair-proxy: 1, any case) is NEVER
//     re-intercepted (loop guard: A must not proxy B's proxied request back);
//   * only the EXACT collection endpoint POST /api/v1/planes is intercepted
//     (named planes, other methods, other paths all fall through);
//   * the quiet delegation trigger requires isOverload() AND status()==Ready —
//     either missing means the legacy local create path (nullopt);
//   * the plane name is extracted from the body ({plane_name}, nested
//     {desired_state: {...}} or {desired_state_v2: {...}}); a body without a
//     name falls through;
//   * the local upsert runs FIRST and a local validation error (non-2xx) is
//     returned as-is — an invalid plan is never delegated;
//   * on success the pair's CreateDelegatedPlan result (UI-shaped payload
//     with delegated:true) is returned; on ANY pair exception the interceptor
//     returns nullopt so the legacy local path handles the request (the local
//     row already exists — the plan simply stays local-only).
#include <communication/communication_http_service.h>
#include <app/controller_connector_service.h>

#include <nlohmann/json.hpp>

#include <cstdio>
#include <stdexcept>
#include <string>

namespace {

using naim::controller::CommunicationHttpService;
using naim::controller::ControllerConnectorService;
// HttpRequest/HttpResponse live in the global namespace (controller_http_types/transport.h)


void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

// Records every delegation entry point the interceptor reaches and returns
// canned results — no DB, no pair session, no network.
class CreateInterceptionStub : public ControllerConnectorService {
public:
  CreateInterceptionStub()
      : ControllerConnectorService(
            "/tmp/naim-create-interceptor-stub.db",  // unused: stubbed below
            "127.0.0.1",
            "node-interceptor-stub",
            1,
            2) {}

  bool overload = false;
  HttpResponse local_response;
  bool local_throws = false;
  ControllerConnectorService::DelegatedLifecycleResult delegated_result;
  int local_create_calls = 0;
  int delegated_calls = 0;
  std::string last_delegated_plane;

  bool isOverload() const override { return overload; }

  HttpResponse ExecuteLocalPlaneCreate(const std::string& /*db_path*/,
                                       const std::string& /*artifacts_root*/,
                                       const HttpRequest& /*request*/) override {
    local_create_calls++;
    if (local_throws) {
      throw std::runtime_error("local create exploded");
    }
    return local_response;
  }

  ControllerConnectorService::DelegatedLifecycleResult
  CreateDelegatedPlan(const std::string& plane_name) override {
    delegated_calls++;
    last_delegated_plane = plane_name;
    return delegated_result;
  }

protected:
  void resolvePing() override {}  // ctor seam: no connector ping in tests
};

HttpRequest MakeCreateRequest(const std::string& body,
                              const std::string& method = "POST",
                              const std::string& path = "/api/v1/planes") {
  HttpRequest request;
  request.method = method;
  request.path = path;
  request.body = body;
  return request;
}

std::optional<HttpResponse> TryCreate(CommunicationHttpService& service,
                                      const HttpRequest& request) {
  return service.TryProxyPlaneCreateRequest("/tmp/unused.db", "/tmp/unused",
                                            request);
}

// 1. Pair-proxy traffic must never be re-intercepted, no matter how
//    "delegatable" the request looks (overloaded + Ready + valid body).
//    Without the guard, A's proxied copy of the request would be proxied
//    again on B (infinite pair loop) — the guard is case-insensitive.
void TestLoopGuardNeverReproxiesPairTraffic() {
  CreateInterceptionStub stub;
  stub.overload = true;
  stub.setStatus(ControllerConnectorService::Ready);
  CommunicationHttpService service(CommunicationHttpSupport{}, stub);

  HttpRequest request = MakeCreateRequest(
      nlohmann::json{{"plane_name", "loop-plane"}}.dump());
  request.headers["X-Naim-Pair-Proxy"] = "1";  // mixed case on purpose
  const auto result = TryCreate(service, request);
  Expect(!result.has_value(),
         "x-naim-pair-proxy: 1 (mixed case) bypasses the create interceptor");
  Expect(stub.local_create_calls == 0,
         "loop-guarded request has NO side effects (local create untouched)");
  Expect(stub.delegated_calls == 0, "loop-guarded request never delegates");
}

// 2. Only the exact collection endpoint POST /api/v1/planes is intercepted;
//    everything else falls through to the legacy path.
void TestOnlyExactCollectionEndpointIsIntercepted() {
  CreateInterceptionStub stub;
  stub.overload = true;
  stub.setStatus(ControllerConnectorService::Ready);
  CommunicationHttpService service(CommunicationHttpSupport{}, stub);
  const std::string body =
      nlohmann::json{{"plane_name", "endpoint-plane"}}.dump();

  Expect(!TryCreate(service, MakeCreateRequest(body, "POST",
                                               "/api/v1/planes/name/start"))
               .has_value(),
         "POST /api/v1/planes/<name>/start is not intercepted by the create path");
  Expect(!TryCreate(service, MakeCreateRequest(body, "POST", "/api/v1/planes/"))
               .has_value(),
         "trailing-slash path is not the exact collection endpoint");
  Expect(!TryCreate(service, MakeCreateRequest(body, "GET", "/api/v1/planes"))
               .has_value(),
         "GET /api/v1/planes is not intercepted (create is POST-only)");
  Expect(!TryCreate(service, MakeCreateRequest(body, "PUT", "/api/v1/planes"))
               .has_value(),
         "PUT /api/v1/planes is not intercepted (create is POST-only)");
  Expect(stub.local_create_calls == 0,
         "no fall-through request may trigger the local create executor");
}

// 3. The quiet delegation trigger: without overload OR without a Ready pair,
//    the request must fall through to the local create path untouched.
void TestTriggerRequiresOverloadAndReadyPair() {
  {
    CreateInterceptionStub stub;
    stub.overload = false;  // free node: never delegates
    stub.setStatus(ControllerConnectorService::Ready);
    CommunicationHttpService service(CommunicationHttpSupport{}, stub);
    Expect(!TryCreate(service,
                      MakeCreateRequest(
                          nlohmann::json{{"plane_name", "free-plane"}}.dump()))
                 .has_value(),
           "a free (non-overloaded) node never delegates creates");
    Expect(stub.local_create_calls == 0,
           "non-overloaded fall-through leaves the local path alone");
  }
  {
    CreateInterceptionStub stub;
    stub.overload = true;
    stub.setStatus(ControllerConnectorService::Available);  // paired, not Ready
    CommunicationHttpService service(CommunicationHttpSupport{}, stub);
    Expect(!TryCreate(service,
                      MakeCreateRequest(
                          nlohmann::json{{"plane_name", "not-ready-plane"}}.dump()))
                 .has_value(),
           "overloaded but pair not Ready -> local create (nullopt)");
    stub.setStatus(ControllerConnectorService::NotAvailable);
    Expect(!TryCreate(service,
                      MakeCreateRequest(
                          nlohmann::json{{"plane_name", "no-pair-plane"}}.dump()))
                 .has_value(),
           "overloaded but pair NotAvailable -> local create (nullopt)");
  }
}

// 4. A body without a recoverable plane name (or an unparsable body) falls
//    through — the interceptor cannot address a plane it cannot name.
void TestBodyWithoutPlaneNameFallsThrough() {
  CreateInterceptionStub stub;
  stub.overload = true;
  stub.setStatus(ControllerConnectorService::Ready);
  CommunicationHttpService service(CommunicationHttpSupport{}, stub);
  Expect(!TryCreate(service, MakeCreateRequest("{}")).has_value(),
         "empty object body has no plane name -> nullopt");
  Expect(!TryCreate(service, MakeCreateRequest("this is not json")).has_value(),
         "unparsable body has no plane name -> nullopt");
  Expect(stub.local_create_calls == 0, "unnamed bodies never reach the local create");
}

// 5. Local validation runs first and a non-2xx local result is returned
//    as-is: an invalid plan must NEVER be delegated to the pair.
void TestLocalValidationErrorIsReturnedAsIs() {
  CreateInterceptionStub stub;
  stub.overload = true;
  stub.setStatus(ControllerConnectorService::Ready);
  stub.local_response.status_code = 400;
  stub.local_response.body =
      nlohmann::json{{"status", "bad_request"}, {"message", "missing runtime"}}.dump();
  CommunicationHttpService service(CommunicationHttpSupport{}, stub);

  const auto result = TryCreate(
      service, MakeCreateRequest(nlohmann::json{{"plane_name", "bad-plane"}}.dump()));
  Expect(result.has_value(),
         "local 400 is returned as an interception result (not nullopt)");
  Expect(result->status_code == 400 &&
             result->body.find("bad_request") != std::string::npos,
         "the local validation error body is relayed verbatim to the user");
  Expect(stub.delegated_calls == 0,
         "an invalid plan is never sent to the pair (CreateDelegatedPlan)");
}

// 6. Happy path: local upsert 2xx -> stage on the pair -> the pair's
//    UI-shaped result (delegated:true) is returned to the user, and the
//    extracted plane name (flat or nested v2 body) is passed through.
void TestHappyPathDelegatesAndRelaysPairResult() {
  CreateInterceptionStub stub;
  stub.overload = true;
  stub.setStatus(ControllerConnectorService::Ready);
  stub.local_response.status_code = 200;
  stub.local_response.body = nlohmann::json{{"status", "ok"}}.dump();
  stub.delegated_result.http_code = 200;
  stub.delegated_result.payload =
      nlohmann::json{{"status", "ok"}, {"action", "create-plane"},
                     {"plane_name", "probe-plane-1"}, {"delegated", true},
                     {"phase", "deploying"}};
  CommunicationHttpService service(CommunicationHttpSupport{}, stub);

  // Nested v2 body (the shape the UI actually sends).
  const auto result = TryCreate(
      service,
      MakeCreateRequest(
          nlohmann::json{{"desired_state_v2",
                          {{"plane_name", "probe-plane-1"},
                           {"plane_mode", "llm"}}}}
              .dump()));
  Expect(result.has_value() && result->status_code == 200,
         "happy path returns the pair's 200 result");
  const auto payload = nlohmann::json::parse(result->body);
  Expect(payload.value("delegated", false) == true &&
             payload.value("action", "") == "create-plane",
         "user sees the pair's UI-shaped delegated create payload");
  Expect(stub.last_delegated_plane == "probe-plane-1" &&
             stub.delegated_calls == 1 && stub.local_create_calls == 1,
         "local upsert ran once, then exactly one CreateDelegatedPlan with "
         "the extracted nested plane name");

  // Flat body shape also resolves the name.
  const auto flat = TryCreate(service,
                              MakeCreateRequest(
                                  nlohmann::json{{"plane_name", "flat-plane"}}.dump()));
  Expect(flat.has_value() && stub.last_delegated_plane == "flat-plane" &&
             stub.delegated_calls == 2,
         "flat {plane_name} body is extracted the same way");
}

// 7. Any pair-side exception (session down, proxy timeout, staging failure)
//    must fall back to the legacy local path: nullopt, with the local row
//    left as-is. This is the "never break the old UI" guarantee.
void TestPairFailureFallsBackToLocalPath() {
  struct ThrowingStub : CreateInterceptionStub {
    ControllerConnectorService::DelegatedLifecycleResult
    CreateDelegatedPlan(const std::string&) override {
      throw std::runtime_error("pair session unavailable");
    }
  };
  ThrowingStub throwing;
  throwing.overload = true;
  throwing.setStatus(ControllerConnectorService::Ready);
  throwing.local_response.status_code = 200;
  CommunicationHttpService service(CommunicationHttpSupport{}, throwing);
  const auto result = TryCreate(
      service,
      MakeCreateRequest(nlohmann::json{{"plane_name", "flaky-plane"}}.dump()));
  Expect(!result.has_value(),
         "CreateDelegatedPlan throwing -> nullopt (legacy local path keeps "
         "the old UI working)");
  Expect(throwing.local_create_calls == 1,
         "the local row was already created (step 1) before the pair failure");
  Expect(throwing.delegated_calls == 0,
         "the failing pair call is recorded but produces no delegated result");
}

}  // namespace

int controller_delegation_create_interceptor_tests() {
  TestLoopGuardNeverReproxiesPairTraffic();
  TestOnlyExactCollectionEndpointIsIntercepted();
  TestTriggerRequiresOverloadAndReadyPair();
  TestBodyWithoutPlaneNameFallsThrough();
  TestLocalValidationErrorIsReturnedAsIs();
  TestHappyPathDelegatesAndRelaysPairResult();
  TestPairFailureFallsBackToLocalPath();
  std::printf("delegation create-plane interceptor: OK\n");
  return 0;
}


