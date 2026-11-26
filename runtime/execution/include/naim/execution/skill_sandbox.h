#pragma once
#if defined(_WIN32)

namespace naim::execution {
// The start helper of skill programs on Windows (naim-skill-sandbox.exe):
//
//   naim-skill-sandbox [--profile NAME] --memory-mb N --cpu-ms T --temp DIR
//                      [--ro DIR]... --status FILE -- <program> <arguments...>
//
// The program starts in a less privileged AppContainer without capabilities
// (no network, no loopback) and in a job with the given memory and CPU time
// limits, one process and one core. It gets the three standard handles of
// the helper. The `--ro` folders get read and execute access for the profile,
// the `--temp` folder also write access. At the end the helper writes
// {"exit": code, "limit": "memory_limit" | "timeout" | ""} to the status
// file and returns the exit code of the program. A wrong command line gives
// exit code 2; a fault of the helper gives exit code 125.
int RunSkillSandbox(int argc, wchar_t **argv);
} // namespace naim::execution
#endif
