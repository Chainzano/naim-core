# naim-node

`naim-node` is the library and the runtime images of the `naim` platform. It has no program for a
user: [`naim-cli`](https://github.com/Chainzano/naim-cli) is the program of the control node and of
the node agents, and it uses this library.
At the product level, the platform is split into:

- `naim`: the control point and operator-facing management surface
- `naim-node`: the managed host agent package that runs on connected nodes

This repository contains the code of both sides. Together they manage plane state, node realization,
model workflows, telemetry, and authenticated interaction endpoints for both application-backed
planes and external clients such as Maglev.

NAIM runs LLM planes on two engines:

- `llama.cpp`: each replica runs `llama-server` directly on the GPUs of its workers, on one node.
  More replicas give more throughput. A gateway infer sends requests to the replicas.
- `vLLM`: one model instance can use tensor parallelism over several workers (`mp` or `ray`).

Supported plane shapes:

- single-replica LLM planes
- replica-parallel LLM planes with a gateway infer and one infer per replica
- backend-only inference planes for external clients
- application-attached LLM planes
- GPU worker planes without an infer service

`desired-state.v2.json` is the canonical plane format. The legacy bundle importer has been removed.

## What It Does

`naim-node` currently provides:

- a SQLite-backed control node (`Naim::Api`, `Naim::Control`) that implements `naim` and stores desired
  state, rollout state, model-library jobs, auth data, plane metadata, and the connected-node
  registry
- a node agent (`Naim::Host`) that implements `naim-node` and realizes compose artifacts, managed
  disks, runtime configs, and host telemetry on managed nodes
- secure outbound `naim-node -> naim` connectivity, so managed nodes can connect from behind NAT
  or firewalls without needing a permanent public IP
- node inventory scans on connect plus periodic rescans, with controller-derived `storage` /
  `compute` role assignment
- `llama.cpp` replica orchestration: each replica on one node, replicas on one or more nodes
- controller-owned interaction endpoints:
  - `/api/v1/planes/<plane>/interaction/status`
  - `/api/v1/planes/<plane>/interaction/models`
  - `/api/v1/planes/<plane>/interaction/chat/completions`
  - `/api/v1/planes/<plane>/interaction/chat/completions/stream`
- hidden-thinking support controlled by the plane operator
- an operator web UI with:
  - plane lifecycle controls
  - connected-node inventory, role, and plane-participation views
  - host and plane telemetry
  - live charts
  - model library management
  - plane creation and editing for `desired-state.v2`
- authenticated access through username/password bootstrap, SSH keys, and WebAuthn
- persistent model-library jobs with stop, resume, hide, delete, and restart recovery

## Current Architecture

At a high level:

- `naim` owns onboarding, desired state, scheduling, plane lifecycle, model-library workflows,
  auth, APIs, and the operator UI
- `naim-node` runs on managed hosts, scans local inventory, dials out to `naim`, and applies the
  control point's host assignments
- the program `naim-cli` is both sides: `naim-cli serve` and `naim-cli node run`
- co-locating `naim` and `naim-node` on the same machine is a supported normal deployment shape
- runtime containers are materialized from rendered compose artifacts and per-instance runtime configs
- LLM planes use `llama.cpp` replicas or `vLLM` tensor parallelism

Canonical node-role rules are currently:

- `storage`: no GPU, disk `> 100 GB`
- `compute`: one or more GPUs, RAM `>= 32 GB`, disk `> 100 GB`

Storage capability is tracked separately from the single `derived_role`, so a `compute` node with
sufficient storage can also be storage-role eligible and operate in both roles when that storage
role is enabled.

Nodes that do not meet either rule stay connected and observable, but they are not eligible for
role-dependent placement until a later scan changes their inventory classification.

A node of `naim-cli` declares its roles in its reports. The controller then gives only a declared
role, and only to a node with the hardware for it.

For replica-parallel `llama.cpp`, the effective instance topology is:

- `app` (optional)
- `infer` gateway, without a GPU
- one `infer` per replica, which runs `llama-server` on the GPUs of its workers
- `worker` GPU slot containers, which hold the GPUs of a replica

## Repository Layout

- `common/`: shared state models, JSON/projector/renderer code, planning, importing, SQLite support
- `control/`: services of the control node: planes, auth, model library, rollout orchestration
- `api/`: HTTP server of the control node, routes, MCP endpoint
- `hostd/`: host agent, telemetry collection, disk lifecycle, local realization logic
- `runtime/`: runtime images and binaries for infer, worker, skills, webgateway, and base
- `config/`: shipped example plane configs and runtime examples
- `scripts/`: build, release, deployment and benchmark scripts
- `docs/`: benchmark notes and design/process documents

The program `naim-cli`, its image and its release are in the repository
[`naim-cli`](https://github.com/Chainzano/naim-cli). The Web UI is in the repository
[`naim-web-ui`](https://github.com/Chainzano/naim-web-ui).
[`docs/project-layout.md`](./docs/project-layout.md) has the full tree.

## Canonical Plane Format

The only supported plane spec is `desired-state.v2.json`.

Shipped examples live under [`config/`](./config):

- [`v2-llm-backend-only`](./config/v2-llm-backend-only)
- [`v2-llm-with-app`](./config/v2-llm-with-app)
- [`v2-llama-backend`](./config/v2-llama-backend)
- [`v2-llama-replicas`](./config/v2-llama-replicas)
- [`v2-maglev-35b-2gpu`](./config/v2-maglev-35b-2gpu)
- [`v2-gpu-worker`](./config/v2-gpu-worker)

See [`config/v2-examples.README.md`](./config/v2-examples.README.md) for a compact overview.

## Runtime Images

The repo ships runtime Dockerfiles for the current stack:

- [`runtime/base/Dockerfile`](./runtime/base/Dockerfile)
- [`runtime/infer/Dockerfile`](./runtime/infer/Dockerfile)
- [`runtime/worker/Dockerfile`](./runtime/worker/Dockerfile)
- [`runtime/skills/Dockerfile`](./runtime/skills/Dockerfile)
- [`runtime/browsing/Dockerfile`](./runtime/browsing/Dockerfile)

Build local dev images with:

```bash
./scripts/build-runtime-images.sh
```

The common dev image names are:

- `naim/base-runtime:dev`
- `naim/infer-runtime:dev`
- `naim/worker-runtime:dev`
- `naim/skills-runtime:dev`
- `naim/webgateway-runtime:dev`

## Dependencies

External C/C++ dependencies are managed through `vcpkg` manifest mode.
Current manifest dependencies include:

- `sqlite3`
- `nlohmann-json`
- `libsodium`

The controller also links against OpenSSL Crypto for native C++ WebAuthn verification. On
Debian/Ubuntu hosts, install `libssl-dev`.

`llama.cpp` is pulled through CMake `FetchContent` at the revision pinned in `CMakeLists.txt`.

On macOS, install prerequisites first:

```bash
brew install pkg-config autoconf automake libtool libomp
```

## Build

### Linux SDK for the CLI

Use GCC 13, Ninja, CMake and a bootstrapped vcpkg checkout. Set `VCPKG_ROOT` to
the checkout. The reference vcpkg revision is `58950f88544e4637524dbd6a01d0317cf4cb77fc`.

```bash
cmake -S . -B build-sdk -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" \
  -DVCPKG_TARGET_TRIPLET=x64-linux -DNAIM_ENABLE_LLAMA_RUNTIME=OFF \
  -DNAIM_ENABLE_VOICE_MODULE=OFF -DNAIM_ENABLE_CEF_BROWSING=OFF
cmake --build build-sdk --target naim-package --parallel 8
ctest --test-dir build-sdk -R '^naim-package-consumer$' --output-on-failure
scripts/release/pack-library.sh build-sdk build-sdk/packed
```

Use the same compiler for the CLI. This profile builds the SDK without the optional
llama.cpp, voice and CEF modules. It does not publish runtime images.
Local image references use `localhost:5000/naim/`. Supply your own images before
deployment. The AMD64 CUDA recipe requires the specified SM120 base image.
Training recipes accept a local image via the `TRAINING_BASE` build argument.
For email notifications, supply the SMTP host, username (sender address) and
password in the transport configuration outside the source tree.

### Other targets


Configure and build with the host-aware scripts:

```bash
./scripts/build-target.sh
```

That default is equivalent to a host build in `Debug`. The scripts now resolve host OS,
architecture, build directory, `vcpkg` toolchain, and CUDA/OpenMP hints automatically.

Build output paths are grouped by platform and architecture. By default they live under
`build/`, but you can relocate the build root with `NAIM_BUILD_ROOT`.

Examples:

- Linux x64: `build/linux/x64`
- Linux arm64: `build/linux/arm64`
- Windows x64: `build/windows/x64`
- macOS arm64: `build/macos/arm64`

You can also resolve a target build directory directly:

```bash
./scripts/print-build-dir.sh
```

Manual configure/build is still supported:

```bash
"$(./scripts/find-cmake.sh)" -S . -B "$(./scripts/print-build-dir.sh)"
"$(./scripts/find-cmake.sh)" --build "$(./scripts/print-build-dir.sh)"
```

Common variants:

```bash
./scripts/build-target.sh Release
./scripts/configure-build.sh
```

Explicit non-host targets still work:

```bash
./scripts/build-target.sh linux x64
./scripts/build-target.sh macos arm64 Release
```

## Windows Builds

Windows builds use the native Windows toolchain even when started from a Remote WSL session:

```powershell
powershell.exe -ExecutionPolicy Bypass -File scripts\windows\build-target.ps1
powershell.exe -ExecutionPolicy Bypass -File scripts\windows\build-target.ps1 -BuildType Release
powershell.exe -ExecutionPolicy Bypass -File scripts\windows\build-target.ps1 -TargetArch arm64 -BuildType Release
```

## Quick Start

Run the tests of a build:

```bash
ctest --test-dir "$(./scripts/print-build-dir.sh)" --output-on-failure
```

To start a control node or a node agent, use the program `naim-cli`. Its repository has the commands
for the installation, the database and the planes.

## Interaction Contract

LLM planes expose a controller-owned OpenAI-compatible interaction surface.
Use the controller as the stable entrypoint rather than talking to raw infer gateways directly.

Core endpoints:

- `GET /api/v1/planes/<plane>/interaction/status`
- `GET /api/v1/planes/<plane>/interaction/models`
- `POST /api/v1/planes/<plane>/interaction/chat/completions`
- `POST /api/v1/planes/<plane>/interaction/chat/completions/stream`

Interaction policy is part of `desired-state.v2` and includes things such as:

- `thinking_enabled`
- default and supported response languages
- hidden-thinking behavior
- completion-policy limits
- system and analysis prompts

## Authentication And Access

The controller includes built-in auth and access control.
Current supported paths include:

- initial admin bootstrap
- username/password login
- SSH key registration and auth flows
- WebAuthn registration and login
- invite-based user registration

The operator UI and controller APIs use the same auth system. The UI uses
`@simplewebauthn/browser` for browser passkey calls only; server-side WebAuthn generation and
verification live in the C++ controller. Local deploys should not require manual npm installation
for authentication.

## Model Library

The model library is controller-backed and persistent.
It currently supports:

- discovery of cached models
- direct downloads into configured roots
- multipart downloads
- placement-aware model import onto connected `storage` or `compute` nodes with sufficient free
  capacity
- compute-only quantization target selection, where the selected `compute` node both stores and quantizes
  the model artifact
- stop, resume, hide, and delete operations
- persistent download jobs across controller restart
- progress reporting in the UI

The model-library HTTP routes are part of the controller API surface.

Current placement contract:

- model import requires an explicit destination node choice
- only nodes with enough free capacity for the full resulting artifact are shown as eligible
- non-quantized imports may target either `storage` or `compute`
- quantized imports may target only `compute`

For plane-local support services, the current target contract is:

- the canonical `SkillsFactory` container lives on `naim`
- replicated `skills-<plane>` runtime containers live on the same machine as the plane's `app`
  container

## Telemetry And Dashboard

The operator UI now includes a real dashboard rather than a stub status page.
Current dashboard capabilities include:

- server telemetry summaries
- host cards with runtime, memory, GPU, disk, and temperature posture
- connected-node role, inventory, and plane participation visibility
- active plane overview
- plane detail modal with status and interaction views
- live charts for key server and plane metrics
- expandable telemetry charts that keep updating while open

Host telemetry includes CPU, memory, GPU, disk, and network summaries when available.

## Benchmarks And Smoke Checks

Useful current scripts:

- [`scripts/benchmark-data-parallel-throughput.sh`](./scripts/benchmark-data-parallel-throughput.sh)
- [`scripts/check-external-inference-contract.sh`](./scripts/check-external-inference-contract.sh)

## Notes On Legacy Material

The repository still contains some older configs, scripts, and benchmark harnesses from earlier
phases. They remain useful as historical reference or narrow diagnostics, but they are not the
primary path anymore.

For new work:

- use `desired-state.v2.json`
- use `llama.cpp` replicas for GGUF models and `vLLM` for tensor parallelism
- prefer controller-owned interaction endpoints
- treat the operator UI, node registry, and model library as first-class project surfaces

## License

NAIM is licensed under the GNU Lesser General Public License, version 3. See [LICENSE](LICENSE) and [COPYING](COPYING). Third-party components keep their own licenses.
