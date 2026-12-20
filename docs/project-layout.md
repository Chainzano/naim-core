# Project Layout

Repository tree and what lives where.

```
naim-node/
├── CMakeLists.txt          Root build: options, toolchain (vcpkg), llama.cpp, CEF, voice
├── vcpkg.json              Third-party dependencies (sqlite3, rocksdb, curl, boost-*)
├── cmake/                  Build helpers: GIT, ccache, CEF, runtime library paths, Naim package
│
├── common/                 Naim::Common — types, config, state, telemetry, storage
├── http/                   Naim::Http — HTTP types, client transport, network manager, server support
├── control/                Naim::Control — control node domain services (no HTTP server or router)
├── operations/             Naim::Operations — operation registry: name, route, input schema
├── client/                 Naim::Client — client of the HTTP API, with the routes of the operation registry
├── api/                    Naim::Api — HTTP server, router, route handlers, MCP endpoint
├── hostd/                  Naim::Host — library of the node agent
├── launcher/               Naim::Install — installation of the node roles
├── contracts/              naim-contracts.json — the contracts for clients without the source
├── server-connector/       Naim::Connector — task delegation relay; naim-server-connector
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
│   └── execution/          Naim::Execution — execution runtime + local-hands; also a standalone
│                           CMake project (Maglev adds it with FetchContent SOURCE_SUBDIR)
│
├── tests/                  naim-tests runner (main.cpp) + the few tests that keep their
│                           own main() (self-reexecuting storage test, llama/vulkan
│                           conditional tests) + helper probes for the Python contract tests
│   ├── api_routes/         requests to each route of the HTTP API, with golden files
│   └── package/            consumer project of the installed Naim package (root ctest
│                           test naim-package-consumer)
├── tools/devtool/          naim-devtool — developer utility
└── var/                    Vendored llama.cpp fork (turboquant)
```

## Module Rules

- Every module has its own `CMakeLists.txt`: `file(GLOB ... CONFIGURE_DEPENDS)`, no explicit file lists and no `REMOVE_ITEM` - a source file always lives in its owning target's directory.
- Public headers live in `<module>/include/naim/<component>/`. `<component>` is the package component name in lower case (`control`, `api`, `host`, `install`, `connector`, `runtime/<name>`). `common` uses `include/naim/<area>/`. Include headers with the full path, for example `#include "naim/control/plane/plane_service.h"`.
- Libraries: no `STATIC`/`SHARED` — static by default, shared with `-DBUILD_SHARED_LIBS=ON`.
- Each package library calls `naim_package_library(<target> <export name>)` from `cmake/NaimPackage.cmake`. The function adds the `Naim::<export name>` alias. It also installs and exports the library. `IN_TREE_ONLY` keeps the library out of the installed package (llama.cpp runtimes, the CEF browsing runtime).
- Executables are thin: the entry point `main.cpp` sits at the module root next to `CMakeLists.txt` (in `runtime/execution` - entry points of separate apps at the project root).
- Test files `*_tests.cpp` live next to the code they test (module `src/` dirs), are excluded from libraries and compiled into `naim-tests` (which has its own `main`). Each globbed suite is registered as its own ctest test: the binary filters itself via `naim-tests <suite>` (the `named_tests` map in `tests/main.cpp`), so `ctest -R <suite>` isolates a single suite and suites run in parallel.
- Platform-specific code lives in dedicated directories (`src/posix/`, `src/windows/`, `src/linux/`); platform selection is a glob of the directory.

## Installed package

`cmake --install <build> --component Naim --prefix <prefix>` installs the `Naim` CMake package:

```cmake
find_package(Naim CONFIG REQUIRED COMPONENTS Common Http Control Operations Client Api Host)
target_link_libraries(app PRIVATE Naim::Api Naim::Host)
```

| Component | Target | CMake target in the tree |
| --- | --- | --- |
| Common | `Naim::Common` | `naim-common` |
| Http | `Naim::Http` | `naim-http` |
| Control | `Naim::Control` | `naim-control` |
| Operations | `Naim::Operations` | `naim-operations` |
| Client | `Naim::Client` | `naim-client` |
| Api | `Naim::Api` | `naim-api` |
| Host | `Naim::Host` | `naim-hostd-core` |
| Install | `Naim::Install` | `naim-launcher-core` |
| Connector | `Naim::Connector` | `naim-server-connector-core` |
| Interaction, Knowledge, Skills, Office | `Naim::Runtime::<Name>` | `naim-<name>-runtime` |
| Browsing | `Naim::Runtime::Browsing` (installed only without CEF) | `naim-webgateway-runtime` |
| Infer, Worker | `Naim::Runtime::Infer`, `Naim::Runtime::Worker` (build tree only: llama.cpp) | `naim-infer-runtime`, `naim-worker-runtime` |
| Execution | `Naim::Execution` (`Naim::Execution::LocalHands` only in a standalone build of `runtime/execution`) | `naim_execution_runtime` |

The package also has files for the programs outside this tree, in the folder `NAIM_SHARE_DIR`: the contracts, the files of the image of `naim-cli`, and the support of its tests. `naim_enable_strict_warnings` gives a target the warnings of this code.

The image `naim/libnaim-dev` has the installed package, the third-party packages with their toolchain file, the shared scripts and `library.json`. `scripts/release/pack-library.sh <build> <folder>` makes these files, and `scripts/release/library-package.sh` sends the image to the registry. The library release makes `<sha>-amd64`, `<sha>-arm64`, their index `<sha>`, and `<sha>-vulkan-amd64`. A manual start of the gate with `publish_package` makes `pr-<sha>`. The registry keeps two releases, so a repository that uses an image keeps it with the tag `retained-<name>` (`library-package.sh retain`) before it uses the image. A package that the registry removed cannot be made again for the same commit: a published release is not built again, because this would also replace its runtime images. Make a library release from a new commit. `origin` in `library.json` is `release`, `gate` or `local`; only a package of a release is for a release of another repository. The libraries are static: use the compiler of `library.json`. The test `naim-package-consumer` uses the same files.

## Dependencies (simplified)

```
naim-common (Naim::Common)
├── naim-http (Naim::Http)
│   ├── naim-control (Naim::Control) ──> naim-interaction-runtime
│   │   └── naim-api (Naim::Api)
│   ├── naim-server-connector-core (Naim::Connector) ──> naim-server-connector
│   └── naim-webgateway-runtime, naim-knowledge-runtime, naim-skills-runtime, naim-office-runtime
├── naim-hostd-core (Naim::Host)
│   └── naim-launcher-core (Naim::Install)
├── naim-infer-runtime ────> naim-inferctl
└── naim-worker-runtime ───> naim-workerd
```

`naim-operations` has no NAIM dependency. `naim-api` links it: the MCP endpoint takes its operations from `OperationRegistry`. To add an operation, add an entry to the class of its module in `operations/src/`. Each route of the HTTP API belongs to an operation or it is in `ExemptRoutes` with a reason. `RouteTable` holds all routes and finds the route of a request. The table does not check access. MCP offers each operation that has no `mcp_exclusion`: the module of the operation is the module of the key, `apply` needs the right `manage`, and the fields of the registry are the input schema. MCP refuses a field that the registry does not have, so the registry must name each field that the handler reads. A field that only the CLI may send is `OperationField::NotForMcp`. An operation that MCP must not offer has a reason from `McpExclusion`. A new module needs an entry in `McpKeys::Modules()` and its own scopes in `service_account_scopes.h`, so a key that exists does not get it. A handler gets a `RoutedRequest` and declares its routes by name in `RouteActions`. `operations/routes.json` is the table for the tests that are not C++: `route_table_tests` compares it with the table, and `tests/api_routes/route_handler_tests.py` checks that each route has a handler. To write the file again, run `naim-tests route_table_tests` with `NAIM_UPDATE_ROUTES_FILE=1`.

`contracts/naim-contracts.json` has the contracts for a client that does not have the source of the library: `contract_version`, the routes, the parts of the Knowledge Vault that the controller forwards, the schema, the templates and the test planes of desired state v2, and the training catalogue with its ready graphs. The repository `naim-web-ui` has a copy of this file, and its tests check that the file has each route that the Web UI calls. The gate of this repository does not check this. The image of the Web UI has the list of these routes. Before a deployment of `naim-cli` and after a rollback, `scripts/ci/check-web-ui-routes.py` compares the list of the Web UI on main with the contracts of the controller. `contracts_file_tests` fails when the file is not current. To write the file again, first write `operations/routes.json`, then run `naim-tests contracts_file_tests` with `NAIM_UPDATE_CONTRACTS_FILE=1`. Increase `contract_version` when a client must change to read the file.

The controller serves the Model Context Protocol at `POST /mcp`. Each request needs an access key, and each answer is one JSON object. `McpEndpoint` (`api/src/mcp/`) checks the HTTP request, `McpProtocol` answers the messages of the protocol revisions 2024-11-05 to 2026-07-28, and `McpToolCalls` runs the four tools `naim_discover`, `naim_describe`, `naim_read` and `naim_apply` with the permissions of the key. The endpoint accepts only a known host in the `Host` header, also when the request comes through a proxy: `localhost`, `127.0.0.1`, `[::1]` and the host of `NAIM_WEBAUTHN_ORIGIN`. A request with an `Origin` header must come from `NAIM_WEBAUTHN_ORIGIN`. `NAIM_MCP_ALLOWED_HOSTS` and `NAIM_MCP_ALLOWED_ORIGINS` add values, with a comma between them. The controller runs 16 requests of one key and 64 requests of all keys at the same time; the next request gets 429 or 503. It reads the key again before each tool call of a batch. The Web UI sends `/mcp` to the controller. `naim-cli mcp serve --stdio` uses the same protocol code for an AI program on the same computer: it reads one message from each line of the standard input and sends the tool calls to `/mcp` of the controller. It runs 16 calls at the same time and keeps the next ones in a queue. At the end of the input it waits 10 seconds for the calls, then it stops them.

The controller gets the address of a client from the last entry of `X-Forwarded-For` when `NAIM_TRUST_PROXY_HEADERS` is set. The Web UI (the `Caddyfile` of the repository `naim-web-ui`) always sends one address in this header. `NAIM_WEB_UI_TRUSTED_PROXIES` has the addresses or ranges of the reverse proxies in front of the Web UI, with a space between them. The Web UI takes the client address from `X-Forwarded-For` only when the request comes from one of them: it is the last entry that is not in the list. For all other requests it sends the address of the connection, so a client cannot name another address. The default is `127.0.0.1/32`: no client of the published port is a proxy. This is correct when there is no proxy. On main, nginx runs on the host, and the Web UI sees it with the gateway address of the Docker network. The release of `naim-web-ui` reads this address for each deployment and each rollback and writes the variable into the service `naim-web-ui` of `docker-compose.yml`; `deploy-main-control-plane.sh` does the same. To use other proxies there, set the variable in `docker-compose.site.yml`. Without the correct value, the controller gets the address of the proxy for each client.

`naim-client` depends only on `naim-operations`. A call names an operation. The method, the path and the fields of the query and the body come from the registry, and a wrong request fails before it is sent: a missing necessary field, or a query field that the operation does not have. The client does not refuse an unknown field of the body. It gives the answer as JSON, because the registry does not describe answers. It sends the credential only to the address of the controller: it checks the certificate of an HTTPS address, follows no redirect and uses no proxy of the environment. `Client::Stream` gives the events of an operation with a stream of server-sent events to an `EventHandler`. The registry names the last event of a stream (`last_event`); a stream that ends without it is lost, and the client throws `ClientTransportError`. The other operations use `Client::Call`. `FileUpload` sends a file to a storage node in parts with the operations `training.uploads.*`. A stopped upload continues from the bytes that the storage node confirmed. `PlaneEditor` does the steps of a plane change: it reads the plane, checks the changed state, makes the merge patch, saves it with the generation that it read, and restarts the plane. `ModelDeletion` starts the deletion of a model and waits for its end. These classes give typed results and throw `ClientRefusedError` with the answer of a refused request. They write no text and ask no question.

`Naim::Install` installs the roles of this computer. `LauncherInstallService` has one typed options structure for each installation, and `NodeInstallService` installs a set of node roles and checks it: the dependencies of the roles, the options without effect, and the roles that an installation would remove. An installation with the agent places the files for the isolation of containers (`NodeSecurityFiles`): `/usr/lib/naim/security/runtime-network.py` and `skill-runner-cgroup.py`, `/etc/naim/security/naim-skill-runner.seccomp.json`, and the AppArmor profiles `naim-gpu-runtime`, `naim-container-runtime` and `naim-skill-runner` in `/etc/apparmor.d`. If AppArmor is on (`/sys/module/apparmor/parameters/enabled` is `Y`), the parser of the computer loads the profiles. The build puts the files from `scripts/` into the library, so a computer needs only the program. `--skip-systemctl` writes the files and does not load the profiles. A user service gets no files. In the two cases the text of the installation tells this and names the command `naim-cli node security`. This command only places the files and loads the profiles. A container uses it with `--host-root`, the mount of the root folder of the computer. The command stops if this folder has no `sys/module`, because then the state of AppArmor is unknown, or if a target folder is a link out of it. Wrong options throw `InstallOptionsError`. The services return what they installed, and `InstallResultText` makes the text of the programs. `naim-cli` reads the command line.

This repository has no program for a user. `naim-cli` starts the server and the agent. Two small programs in `tests/` start the same classes for the tests: `naim-control-server-fixture` is the control node of the API route tests, and `naim-node-assignment-fixture` does the assignments of one node. They are not installed and are not in an image.

`ControlNode` in `Naim::Api` is the server of a control node. `Serve` ends when another thread requests a stop with its `std::stop_token`. Then it closes the connections without a request, gives the open requests 3 seconds, closes their connections too, and waits for the end of their threads. It installs no handler for SIGTERM or Ctrl+C: a program uses `StopSignal` from `Naim::Common`. `StopSignal` ends the process after `ControlNode::kStopLimit` (8 seconds) if a request still waits for another computer. The server takes its settings from `ControlNodeOptions::settings` (`ControlNodeSettings`): addresses, public links, sign-in, MCP callers, knowledge, model tools, mail, telemetry, retention and skills. Its services get them from their constructors and read no environment variable, so two control nodes with different settings can work in one process. A program that uses the `NAIM_*` variables reads them with `ControlNodeSettingsLoader`. `naim-cli` does this one time at its start. The retention (`NAIM_EVENT_LOG_RETENTION_CAPACITY`, `NAIM_PROXY_ASSIGNMENT_RETENTION_CAPACITY`) is an exception: the server saves it in the state database at its start, and a local command uses the saved values, not its own variables.

`naim-cli` is the command line program and the program of a node. It has its own repository, `naim-cli`, and uses the package image of this library. Commands for a controller use `Naim::Client`. The commands for this computer use `Naim::Api`, `Naim::Host` and `Naim::Install`. Each operation of the registry has a command, and `operation_commands_tests` of that repository checks this: `naim-cli planes start <id>` runs `planes.start`. A module also has its name in the singular. The program makes the arguments and the options from the fields of the operation; `--json` gives the complete body. `op list` shows the operations, `op describe <operation>` shows the arguments, and `op run <operation> --args <json>` runs an operation with arguments in the form of the MCP tools. `api <METHOD> <path>` runs the operation of a route. `--output json` gives the complete answer; the default is a table. The answer goes to the standard output and an error to the standard error. The exit codes are: 0 done, 1 the controller refused the operation, 2 the command is wrong and nothing was sent, 3 there is no complete answer, or the program cannot write it. An address that is not of this computer must have a scheme. The gate of the repository `naim-cli` builds and tests the program.

The credential of `naim-cli` is, in this order: the access key in the file of `--key-file`, a credential of the environment, or the session of `naim-cli login <user>`. As ssh does, the program refuses the file with the key or the session when the user owns it and other users have rights to it. The login uses an SSH key that the user added in the Web UI. `ssh-keygen` signs a message of the controller, so the private key can stay in an SSH agent. The session has the rights of the user and ends after 8 hours, with `naim-cli logout`, or when the user deletes an SSH key. `sessions.json` in `~/.config/naim` keeps the token, and only the user can read the file. A session of `naim-cli` cannot change what gives access to the platform: users, sign-in methods, invites, login links, keys, secured connections and links between controllers. These changes need the Web UI. It can read users, invites, login links and keys with the same rights as in the Web UI, and never a secret or a hash. So it cannot read the sessions of a user: their ID is the hash of the token. The message has the host name of the controller, and `naim-cli` signs it only for the host of its address. So the controller must know its name: it permits the sign-in only with the host of `NAIM_WEBAUTHN_ORIGIN`, or with a loopback address in a direct connection on the computer of the controller. A controller in a container sees the address of the container network, so there the sign-in needs the host of `NAIM_WEBAUTHN_ORIGIN`.

Some work needs more than one operation. These commands do it: `planes edit <plane>` opens the plane in `$VISUAL` or `$EDITOR` and saves only the changed fields (a change after which a service does not use its stored data needs `--detach-data`, and the plane restarts only with `--restart`), `models add <owner/name>` inspects a repository of Hugging Face and starts the download, `models remove <id>` deletes a model and waits for the end of the deletion, `chat ask <plane>` shows an answer while the model writes it, and `training upload <file>` sends a file in parts and continues a stopped upload with `--resume`.

These commands work on this computer and do not call a controller: `serve` is the server of a control node (`ControlNode` in `Naim::Api`, with the Skills Factory in the same process), `db init` makes its database, `access bootstrap <user> --ssh-key <file>` makes the first administrator while there is no user, and `node connect` accepts a node in the database. `access key issue --db <file> --name <name> --scopes <a,b> --expires-in-sec <n>` gives a script an access key for 2 hours or less, with the secret in the output, and `access key revoke --db <file> --name <name>` ends it. `access grant issue --db <file> --plan-fingerprint <SHA-256> --node-public-key <file> --accounts <file> --output <new file>` makes the grant that the installer of a product exchanges for its access keys. The grant is valid for 3600 seconds or less (`--expires-in`). `nodes release queue --db <file> --manifest <file or ->` does the work of `nodes release rollout` for a script: the route accepts only the session of an administrator. `node install --role control,compute` writes the configuration and the services of the roles of this computer, and `node service` starts, stops or removes them. The agent reports the roles of its configuration. The controller gives a role only to a node with the hardware for it. `node run` is the program of a service: one role in one process. The roles `compute` and `storage` are the node agent (`NodeAgent` in `Naim::Host`): one long process that does the assignments, reports the node, sends its telemetry and serves its peers. `node restore`, `node state`, `node runtime status`, `node disks trim` and `node doctor` are for a node. They read the configuration file of the node (`--config`), and an option has priority over it. The default output is text, and `--output json` gives the result as JSON. Then the messages of the work go to the standard error. `serve` and `node run` have no result. The exit codes are the same as for the other commands: 1 when the work failed, and 2 when the command is wrong and nothing changed.

The image of `naim-cli` has the program and the packages for all roles of a node. A container must name its role: `serve`, or `node run`. `scripts/deploy` deploys this image for the control node (the service `naim-controller`) and for the node agents (the service `naim-hostd`).

A release rollout (`ManagedReleaseRollout`) updates the connected nodes and the Knowledge Vaults. The manifest has one or more of the images `naim-cli` and `knowledge-runtime`, and for a GPU backend that is not the backend of the release, for example, `naim-cli-vulkan`. A node takes the `cli_image` of its assignment. A node that reports the removed program `naim-hostd` keeps its version. The answer names each node and each vault that keeps its version, with the reason.

The image of `naim-cli` has its own release, the workflow `NAIM CLI release` of the repository `naim-cli`: it publishes `naim-cli:<sha>` for AMD64 and ARM64 and `naim-cli:<sha>-vulkan-amd64`, and it deploys the control node of main and the node agents. The library release does not build this image.

`naim-control` does not depend on `naim-api`. It has no HTTP server or router. It links `naim-http` because the services that are HTTP clients of runtimes and nodes (the knowledge, office, voice and browsing proxies, the campus and skill-runner transports) use the transport. The knowledge, office, voice, browsing and application proxies return a `RuntimeResult`: the answer of the runtime as `HttpResponse`, or a `ServiceResult` when the service refuses the request. `naim-api` maps it to the HTTP answer.

`RuntimeProxyQueue` (`control/src/host/`) is the only place that puts a runtime request into the queue of a node. `RuntimeProxyStream` is the same for an answer in parts.

The agent of a node sends its requests to `HostdHttpService` in `naim-api`. That class checks the node, decrypts the request and gives the status code. The rules are in `naim-control`: `HostAssignmentClaims` gives the assignments to a node, `HostAssignmentReports` records the progress and the result and what they change in planes, vaults, models and training jobs. `NodeReport`, `NodePeerLinks`, `NodeTransferTickets`, `ModelFileRequests`, `NodeStorageFiles` and `TrainingBudgetExchange` do the other requests of a node.

The API and the commands on this computer use the same services for accounts (`control/src/auth/`): `FirstAdministrator`, `UserAccounts`, `UserSshKeys`, `RegistrationInvites`, `AccessKeys` and `InstallationGrants`. The creation, the rotation and the end of an access key write one audit event in the service. The sign-ins are in the same folder: `LoginLinks`, `CliSessions`, `PlaneSshSignIn` with `SecuredConnectionSignIn`, and `SecuredConnections` for the users of secured connections. The API checks who can make the change. `PlaneStateChanges` (`control/src/plane/`) has the rules for a new state of a plane: the merge of a patch, the hidden values and the changes that need an approval. The executors of the task delegation are in `control/src/delegation/`: `ExecutorProfiles` has the local policy and `TaskExecutor` runs a task. `TaskDelegationHttp` in `naim-api` reads the requests, and `ControllerApiClient` gives an executor the API of its own controller.

No service in `naim-control` takes an `HttpRequest`. The knowledge and office proxies take `KnowledgeVaultRequest` and `PlaneOfficeRequest`. These types name each value of a client that can go to a runtime, and they have no field for client headers other than the content type. `KnowledgeVaultRequestReader` and `PlaneOfficeHttpService` in `naim-api` read the HTTP request. The controller sets the protected scopes, the client sync context and the retrieval trace only from typed parameters after its own checks. `runtime_proxy_characterization_tests` fails if a client header sets one of them. The event stream of an office is `PlaneOfficeStream` in `naim-control`, and `PlaneOfficeStreamServer` in `naim-api` writes it to the client socket.

The training domain does not use the HTTP types. The `Training*HttpService` classes in `naim-api` read the requests. Each training operation in `naim-control` takes the identity of the caller and checks the access itself. `TrainingCaller` is the credentials of a request or the name of a controller component, for example the workflow pump.

`AuthSupportService` takes `AuthCredentials` (session tokens, bearer token, plane runtime headers, MCP identity). `AuthRequestCredentials` in `naim-api` makes them from the HTTP request. `HttpRequestReader` in `naim-http` reads headers, cookies, the origin and the remote address of a request. `HttpMessageSupport` in `naim-http` makes JSON responses and reads query parameters and JSON bodies. The JSON library uses recursion, so a very deep text ends the program. `JsonBodyCheck` refuses each request with more than 128 levels before a handler reads it, and `JsonDepth` is the check for other texts.

The other domain services take JSON bodies or typed inputs and return `naim::controller::ServiceResult` (`control/include/naim/control/infra/service_result.h`): a `ServiceOutcome` and a JSON payload. The `*_http_service` handler in `naim-api` reads the request and makes the HTTP response. `ServiceOutcomeCode::Of` gives the HTTP status of an outcome.

Open item: the C++ namespaces do not follow the components yet. `naim-http`, `naim-control` and `naim-api` all use `naim::controller`. The target namespaces are `naim::http`, `naim::control` and `naim::api`.
