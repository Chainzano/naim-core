# Project Layout

Repository tree and what lives where.

```
naim-node/
├── CMakeLists.txt          Root build: options, toolchain (vcpkg), llama.cpp, CEF, voice
├── vcpkg.json              Third-party dependencies (sqlite3, rocksdb, curl, boost-*)
├── cmake/                  Build helpers: GIT, ccache, CEF, runtime library paths
│
├── common/                 naim-common — base: types, config, state, telemetry, HTTP transport
├── controller/             naim-controller — control-point HTTP daemon (core + thin main.cpp)
├── hostd/                  naim-hostd — host daemon (core + thin main.cpp)
├── launcher/               naim-node — launcher (core + thin main.cpp)
├── server-connector/       naim-server-connector — task delegation relay
│
├── runtime/
│   ├── browsing/           naim-webgatewayd — CEF browser (core + thin main.cpp)
│   ├── knowledge/          naim-knowledged — knowledge base (RocksDB)
│   ├── skills/             naim-skillsd — skills factory
│   ├── skill-runner/       naim_skill_runner — program skill executor (Python, bubblewrap)
│   ├── egress/             outbound broker — signed public web reads of the webgateway (Python)
│   ├── interaction/        naim-interactiond — interaction service
│   ├── office/             naim-officed — plane agent office
│   ├── infer/              naim-inferctl — llama.cpp inference
│   ├── worker/             naim-workerd — worker on llama.cpp
│   ├── voice/              naim-voice-moduled — whisper (separate ExternalProject, own CMake)
│   └── execution/          Standalone SDK project: execution runtime + local-hands (own CMake)
│
├── tests/                  naim-tests runner (main.cpp) + the few tests that keep their
│                           own main() (self-reexecuting storage test, llama/vulkan
│                           conditional tests) + helper probes for the Python contract tests
├── tools/devtool/          naim-devtool — developer utility
└── var/                    Vendored llama.cpp fork (turboquant)
```

## Module Rules

- Every module has its own `CMakeLists.txt`: `file(GLOB ... CONFIGURE_DEPENDS)`, no explicit file lists and no `REMOVE_ITEM` - a source file always lives in its owning target's directory.
- Libraries: no `STATIC`/`SHARED` — static by default, shared with `-DBUILD_SHARED_LIBS=ON`.
- Executables are thin: the entry point `main.cpp` sits at the module root next to `CMakeLists.txt` (in `runtime/execution` - entry points of separate apps at the project root).
- Test files `*_tests.cpp` live next to the code they test (module `src/` dirs), are excluded from libraries and compiled into `naim-tests` (which has its own `main`). Each globbed suite is registered as its own ctest test: the binary filters itself via `naim-tests <suite>` (the `named_tests` map in `tests/main.cpp`), so `ctest -R <suite>` isolates a single suite and suites run in parallel.
- Platform-specific code lives in dedicated directories (`src/posix/`, `src/windows/`, `src/linux/`); platform selection is a glob of the directory.

## Dependencies (simplified)

```
naim-common
├── naim-controller-http ──> naim-controller, -interactiond, -server-connector,
│                            -webgatewayd, -knowledged, -skillsd
├── naim-hostd-core ───────> naim-hostd
│                            └── naim-launcher-core ──> naim-node
├── naim-infer-runtime ────> naim-inferctl
└── naim-worker-runtime ───> naim-workerd
```
