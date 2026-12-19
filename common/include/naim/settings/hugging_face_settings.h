#pragma once

#include <string>

namespace naim {

// The Hugging Face account and tools of a program.
struct HuggingFaceSettings {
  // The folder with the access token. Without it the program has no account.
  std::string home;
  // An `hf` program that has priority over the installed ones.
  std::string cli;
  std::string python = "/opt/naim/huggingface/bin/python";
  // The program that checks and stores a token.
  std::string auth_script = "/runtime/common/hugging_face_auth.py";
};

}  // namespace naim
