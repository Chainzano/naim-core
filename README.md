![Chainzano — NAIM Core](docs/brand/cover.png)

[Wiki](https://github.com/Chainzano/naim-core/wiki) · [NAIM CLI](https://github.com/Chainzano/naim-cli) · [NAIM Web UI](https://github.com/Chainzano/naim-web-ui) · [Chainzano](https://chainzano.com/products/naim) · [LGPL v3](LICENSE)

# NAIM Core

NAIM Core is the C++ library behind NAIM. The controller schedules workloads, places models and tracks the state of each node. A managed host reports its resources and applies the assignments it receives.

Start with the [Linux SDK](#build-the-linux-sdk) to build the CLI. To deploy a model, [choose a plane example](https://github.com/Chainzano/naim-core/wiki/Select-a-plane-example). A plane describes a group of services and the resources they need.

See [model library export](docs/model-library-export.md) for controlled GGUF downloads and the client cache.

## Build the Windows x64 SDK

Use an x64 MSVC developer shell with PowerShell 7, CMake, Git and Ninja.
Set `VCPKG_ROOT` to a bootstrapped vcpkg checkout at the revision below.
Use the same compiler for Core and the CLI. For a CLI build, check out
the Core revision from the CLI file `library.lock.json` first.

```powershell
cmake --preset windows-x64
cmake --build --preset windows-x64 --parallel 8
ctest --test-dir build/windows/x64 --output-on-failure --no-tests=error
./scripts/release/pack-library.ps1 build/windows/x64 build/windows/sdk
```

The last command requires a new output directory. It installs the Release
libraries, headers, CMake files, dependency packages and `library.json`.
This CPU profile excludes llama.cpp, CEF and the voice module. Use a Linux
worker for managed training. The Windows client can submit jobs to that worker.

## Build the Linux SDK

Use a Linux x64 build host with GCC 13, CMake 3.22 or later, Ninja, Git, and Python 3. Use a bootstrapped vcpkg checkout and set `VCPKG_ROOT` to its path. The reference vcpkg revision is `58950f88544e4637524dbd6a01d0317cf4cb77fc`.

When you build for `naim-cli`, use the `naim-core` commit in the CLI repository's `library.lock.json`. Use the same compiler version and target architecture for both builds.

From the root of this repository, run the following command.

```bash
cmake -S . -B build-sdk -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" \
  -DVCPKG_TARGET_TRIPLET=x64-linux -DNAIM_ENABLE_LLAMA_RUNTIME=OFF \
  -DNAIM_ENABLE_VOICE_MODULE=OFF -DNAIM_ENABLE_CEF_BROWSING=OFF \
  -DNAIM_ENABLE_TESTS=ON
cmake --build build-sdk --target naim-package --parallel 8
ctest --test-dir build-sdk -R '^naim-package-consumer$' --output-on-failure --no-tests=error
scripts/release/pack-library.sh build-sdk build-sdk/packed
```

The packing script requires a new or empty destination directory. The result contains the installed `Naim` CMake package, the vcpkg packages, and `library.json`. Use `build-sdk/packed` as the SDK directory in the CLI build instructions.

This profile disables the optional llama.cpp, voice, and CEF modules. Build runtime images separately. Local image references use `localhost:5000/naim/`. The AMD64 CUDA recipe requires the specified SM120 base image. Training recipes accept a local image through the `TRAINING_BASE` build argument.

C++ dependencies are listed in [vcpkg.json](vcpkg.json). The controller also links OpenSSL. Install `libssl-dev` on Debian or Ubuntu if the toolchain does not supply OpenSSL. The runtime build uses the llama.cpp revision pinned in [CMakeLists.txt](CMakeLists.txt).

## Build and test on the host

On Linux or macOS, run the following command.

```bash
./scripts/build-target.sh
ctest --test-dir "$(./scripts/print-build-dir.sh)" --output-on-failure
```

The scripts select the host platform and architecture. The default configuration is Debug. Build files go in `build/<os>/<arch>`. Set `NAIM_BUILD_ROOT` to use another directory. To build Release, run `./scripts/build-target.sh Release`.

On macOS, install the build prerequisites first:

```bash
brew install pkg-config autoconf automake libtool libomp
```

For Windows, run the native PowerShell build script:

```powershell
.\scripts\windows\build-target.ps1 -BuildType Release
```

Use `-TargetArch arm64` to select the Windows ARM64 target.

## Planes and runtime images

Use `desired-state.v2.json` to specify a plane. Select a configuration from the [example index](config/v2-examples.README.md) or the table below. Set the node names, image references, and model paths for your deployment before you apply the configuration.

| Example | Use |
| --- | --- |
| [Backend-only LLM](config/v2-llm-backend-only/desired-state.v2.json) | Serve an LLM to external clients. |
| [LLM with an application](config/v2-llm-with-app/desired-state.v2.json) | Run an application and inference in one plane. |
| [Replicas on different nodes](config/v2-llama-backend/desired-state.v2.json) | Run independent llama.cpp replicas on different nodes. |
| [Replicas on one node](config/v2-llama-replicas/desired-state.v2.json) | Run llama.cpp replicas with a shared inference gateway. |
| [GPU workers](config/v2-gpu-worker/desired-state.v2.json) | Run GPU worker containers without an inference service. |

Each llama.cpp replica runs on one node. An inference gateway routes requests across replicas. vLLM supports tensor parallelism within a model instance.

To build runtime images locally, run the image script on a Linux build host with a working Docker connection. The script builds the runtime binaries and assembles the images.

```bash
./scripts/build-runtime-images.sh
```

CMake generates the [base](runtime/base/Dockerfile.in), [GPU base](runtime/gpu-base/Dockerfile.in), [infer](runtime/infer/Dockerfile.in), and [worker](runtime/worker/Dockerfile.in) recipes. The image script stages the generated files and native binaries. The [skills](runtime/skills/Dockerfile) and [browsing](runtime/browsing/Dockerfile) recipes are also in the source tree. The browsing recipe builds the web gateway image.

The defaults include `naim/base-runtime:dev`, `naim/infer-runtime:dev`, `naim/worker-runtime:dev`, `naim/skills-runtime:dev`, and `naim/webgateway-runtime:dev`. Set the image references and select a GPU backend for the deployment. Supply credentials through the applicable deployment configuration outside the source tree.

## Control and host services

For email notifications, configure the SMTP host, username (sender address) and password outside the source tree.

- The SQLite-backed controller stores plane and rollout state, access records, model jobs, and the node registry.
- Managed hosts connect outbound to the controller. They scan inventory when they connect and periodically after that. They apply assignments, render runtime configuration, and report telemetry.
- The controller checks declared roles against inventory. Compute requires at least one GPU, at least 32 GiB of RAM, and more than 100 GiB of disk. A host that declares storage can qualify with more than 100 GiB of disk, with or without a GPU. With no declared roles, the default storage classification applies to hosts without a GPU that meet the disk threshold. The controller can enable storage use on an eligible compute host with a configured storage root.
- The model library can discover cached models, download and import models, and retain job state across controller restarts. Imports require a node with enough free space for the result. Quantization runs on the selected compute node.
- The controller provides administrator setup, password and SSH key authentication, WebAuthn, and user registration by invitation. The Web UI uses the same access controls and shows available CPU, memory, GPU, disk, network, and plane telemetry.

## Controller API

Send plane-scoped inference requests to the controller. The [external inference contract](docs/external-inference-contract.md) gives the routes, request fields, response behavior, and streaming format. The [machine-readable contract](contracts/naim-contracts.json) lists controller routes and data requirements.

For a contract check against a configured controller, see [the check script](scripts/check-external-inference-contract.sh). For throughput measurement, see [the replica benchmark](scripts/benchmark-data-parallel-throughput.sh).

## Source layout

| Directory | Contents |
| --- | --- |
| [common](common/) | Shared state, validation, rendering, planning, and storage code. |
| [control](control/) and [api](api/) | Controller services and HTTP routes. |
| [hostd](hostd/) | Host inventory, assignments, disk management, and telemetry. |
| [client](client/) and [server-connector](server-connector/) | Client and connection libraries. |
| [runtime](runtime/) | Runtime services and container recipes. |
| [config](config/) and [contracts](contracts/) | Plane examples and the controller contract. |
| [scripts](scripts/) and [tests](tests/) | Build, release, and verification tools. |

See the [architecture](docs/architecture.md) and [project layout](docs/project-layout.md) for details.

## License

NAIM is licensed under the GNU Lesser General Public License, version 3. See [LICENSE](LICENSE) and [COPYING](COPYING). Third-party components keep their own licenses.
