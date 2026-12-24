#include "naim/runtime/peer_image_policy.h"

#include <iostream>
#include <stdexcept>
#include <string>

namespace {

void Expect(const bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error(message);
}

}  // namespace

int peer_image_policy_tests() {
  for (const auto* image :
       {"chainzano.com/naim/naim-cli:f4a823eae08ca3bd8ac650f48406352c0efca1bf-vulkan-amd64",
        "chainzano.com/naim/training-runtime:0123456789abcdef",
        "localhost:5000/naim/hostd:f4a823eae08ca3bd8ac650f48406352c0efca1bf-vulkan-amd64",
        "localhost:5000/naim/infer-runtime:f4a823eae08ca3bd8ac650f48406352c0efca1bf",
        "localhost:5000/naim/maglev-owner:7512cce-arm64",
        "localhost:5000/naim/apps/office_ui:0123456789abcdef"}) {
    Expect(naim::PeerImagePolicy::IsTransferable(image), std::string("image must be accepted: ") + image);
  }
  for (const auto* image :
       {"chainzano.com/naim/naim-cli:latest",
        "chainzano.com/naim/naim-cli@sha256:0123456789abcdef",
        "chainzano.com/naim-extra/naim-cli:abcdef0",
        "chainzano.com.example/naim/naim-cli:abcdef0",
        "chainzano.com/naim/../naim-cli:abcdef0",
        "localhost:5000/naim/maglev-owner:latest-arm64",
        "localhost:5000/naim/hostd:dev",
        "localhost:5000/naim/hostd:abc123",
        "localhost:5000/naim/hostd@sha256:0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
        "localhost:5000/naim/hostd",
        "localhost:5000/other/hostd:f4a823eae08ca3bd8ac650f48406352c0efca1bf",
        "docker.io/library/postgres:f4a823eae08ca3bd8ac650f48406352c0efca1bf",
        "localhost:5000/naim/Hostd:f4a823eae08ca3bd8ac650f48406352c0efca1bf",
        "localhost:5000/naim/../hostd:f4a823eae08ca3bd8ac650f48406352c0efca1bf",
        "localhost:5000/naim/hostd:f4a823e-",
        "localhost:5000/naim/hostd:f4a823e-arm64 ; rm -rf /",
        "localhost:5000/naim/hostd:f4a823e-arm64'x",
        "localhost:5000/naim//hostd:f4a823eae08ca3bd8ac650f48406352c0efca1bf",
        "localhost:5000/naim/hostd:",
        "localhost:5000/naim/hostd:f4a823eae08ca3bd8ac650f48406352c0efca1bf0123456789abcdef012345678",
        "localhost:5000/naim/hostd:f4a823e-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"}) {
    Expect(!naim::PeerImagePolicy::IsTransferable(image), std::string("image must be refused: ") + image);
  }
  for (const auto* endpoint : {"http://127.0.0.1:1", "http://192.0.2.1:65535"}) {
    Expect(naim::PeerImagePolicy::IsDirectEndpoint(endpoint), "invalid direct image endpoint");
  }
  for (const auto* endpoint : {"", "http://0.0.0.0:1", "http://224.0.0.1:1", "http://peer:1",
                               "http://192.0.2.1", "http://192.0.2.1:0", "http://192.0.2.1:65536",
                               "http://192.0.2.1:01", "http://192.0.2.1:1/path"}) {
    Expect(!naim::PeerImagePolicy::IsDirectEndpoint(endpoint), "unexpected image endpoint");
  }
  Expect(naim::PeerImagePolicy::TicketEntry("localhost:5000/naim/hostd:abcdef0") ==
             "naim-image:localhost:5000/naim/hostd:abcdef0",
         "ticket entry must name the image");
  Expect(naim::PeerImagePolicy::ContentId("linux/amd64 [\"sha256:a\"]\n") ==
                 naim::PeerImagePolicy::ContentId("linux/amd64 [\"sha256:a\"]") &&
             naim::PeerImagePolicy::ContentId("linux/amd64 [\"sha256:a\"]").starts_with("sha256:") &&
             naim::PeerImagePolicy::ContentId("\n").empty(),
         "content ids must ignore the line end and refuse empty output");
  // Same ordered diff IDs as the offline release verifier test.
  const std::string layers = "linux/amd64 [\"sha256:" + std::string(64, '1') +
                             "\",\"sha256:" + std::string(64, '2') + "\"]";
  Expect(naim::PeerImagePolicy::ContentId(layers) ==
             "sha256:105ae906d0b3aabf4bff4f2bacbc6b27b1435585189ae85ad52fe619820d38e5",
         "Hostd layer pin differs from the offline release verifier");
  std::cout << "ok: peer-image-reference-policy\n";
  return 0;
}
