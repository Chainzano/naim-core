// naim-plane-link: the relay of a plane link (see PlaneLinkRelay). It is a
// separate program without llama.cpp, so it starts in a container without
// GPUs and without the NVIDIA driver libraries.
//
//   naim-plane-link <in|out> --listen-port <port> --target <host>:<port>
//
// The key is in NAIM_PLANE_LINK_KEY.

#include <cstdlib>
#include <exception>
#include <iostream>
#include <utility>

#include "naim/runtime/infer/runtime/plane_link_relay.h"

int main(int argc, char** argv) {
  try {
    auto options = naim::infer::PlaneLinkRelay::ParseArguments(argc, argv);
    const char* key = std::getenv("NAIM_PLANE_LINK_KEY");
    options.key = key == nullptr ? "" : key;
    return naim::infer::PlaneLinkRelay(std::move(options)).Run();
  } catch (const std::exception& error) {
    std::cerr << "[naim-plane-link] " << error.what() << "\n"
              << "usage: naim-plane-link <in|out> --listen-port <port> --target <host>:<port>\n";
    return 2;
  }
}
