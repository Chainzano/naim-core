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
       {"registry.example.org/naim/hostd:f4a823eae08ca3bd8ac650f48406352c0efca1bf-vulkan-amd64",
        "registry.example.org/naim/infer-runtime:f4a823eae08ca3bd8ac650f48406352c0efca1bf",
        "registry.example.org/naim/maglev-owner:7512cce-arm64",
        "registry.example.org/naim/apps/office_ui:0123456789abcdef"}) {
    Expect(naim::PeerImagePolicy::IsTransferable(image), std::string("image must be accepted: ") + image);
  }
  for (const auto* image :
       {"registry.example.org/naim/maglev-owner:latest-arm64",
        "registry.example.org/naim/hostd:dev",
        "registry.example.org/naim/hostd:abc123",
        "registry.example.org/naim/hostd@sha256:0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
        "registry.example.org/naim/hostd",
        "registry.example.org/other/hostd:f4a823eae08ca3bd8ac650f48406352c0efca1bf",
        "docker.io/library/postgres:f4a823eae08ca3bd8ac650f48406352c0efca1bf",
        "registry.example.org/naim/Hostd:f4a823eae08ca3bd8ac650f48406352c0efca1bf",
        "registry.example.org/naim/../hostd:f4a823eae08ca3bd8ac650f48406352c0efca1bf",
        "registry.example.org/naim/hostd:f4a823e-",
        "registry.example.org/naim/hostd:f4a823e-arm64 ; rm -rf /",
        "registry.example.org/naim/hostd:f4a823e-arm64'x",
        "registry.example.org/naim//hostd:f4a823eae08ca3bd8ac650f48406352c0efca1bf",
        "registry.example.org/naim/hostd:",
        "registry.example.org/naim/hostd:f4a823eae08ca3bd8ac650f48406352c0efca1bf0123456789abcdef012345678",
        "registry.example.org/naim/hostd:f4a823e-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"}) {
    Expect(!naim::PeerImagePolicy::IsTransferable(image), std::string("image must be refused: ") + image);
  }
  Expect(naim::PeerImagePolicy::TicketEntry("registry.example.org/naim/hostd:abcdef0") ==
             "naim-image:registry.example.org/naim/hostd:abcdef0",
         "ticket entry must name the image");
  Expect(naim::PeerImagePolicy::ContentId("linux/amd64 [\"sha256:a\"]\n") ==
                 naim::PeerImagePolicy::ContentId("linux/amd64 [\"sha256:a\"]") &&
             naim::PeerImagePolicy::ContentId("linux/amd64 [\"sha256:a\"]").starts_with("sha256:") &&
             naim::PeerImagePolicy::ContentId("\n").empty(),
         "content ids must ignore the line end and refuse empty output");
  std::cout << "ok: peer-image-reference-policy\n";
  return 0;
}
