# Architecture Notes

`naim-node` now sits inside a two-part product architecture:

- `naim` is the control point and operator-facing management surface
- `naim-node` is the managed host agent package that realizes work on connected nodes

This repository contains the library of both sides and the runtime images:

- `Naim::Api` and `Naim::Control` are the implementation of the `naim` control point
- `Naim::Host` is the implementation of the host agent
- `Naim::Install` installs the node roles, including a co-located setup

The program `naim-cli` runs both sides. It has its own repository and uses this library. On the
servers, the container `naim-controller` runs `naim-cli serve`, and the container `naim-hostd` runs
`naim-cli node run`.

The default remote-host pattern is no longer "controller reaches directly into every host". The
canonical deployment model is that `naim-node` dials out to `naim`, which allows managed nodes to
live behind NAT, firewalls, or dynamic addressing without requiring a permanent public IP.

## Product Split

`naim` owns:

- node onboarding and registry
- desired state, plane lifecycle, scheduling, and reconciliation
- model-library workflows, including download, conversion, and quantization orchestration
- authenticated HTTP APIs, operator UI, and browser-facing read models
- cluster telemetry aggregation, node role derivation, and plane participation views

`naim-node` owns:

- local inventory scans for CPU, RAM, disk, GPU, and runtime posture
- local realization of compose artifacts, runtime configs, disks, and containers
- node-local telemetry and observed-state reporting
- the secure outbound connection back to `naim`

## Node Onboarding And Roles

Managed node lifecycle:

1. the operator adds a node in `naim`
2. `naim` generates a random onboarding key for that node
3. the operator installs the node with that key (`naim-cli node install`)
4. the node agent authenticates and opens the outbound channel to `naim`
5. if TLS/SSL already protects that channel, no extra stream-encryption layer is required
6. otherwise the host-agent channel must apply its own stream encryption
7. the node is scanned on connect and rescanned every hour
8. `naim` derives the node role from the latest observed inventory and may change that role after
   later rescans

Canonical role rules:

- `storage`
  - no GPU
  - disk capacity `> 100 GB`
- `compute`
  - one or more GPUs
  - RAM `>= 32 GB`
  - disk capacity `> 100 GB`

Storage capability is tracked independently from the single `derived_role`. A node can therefore
be derived as `compute` and also be storage-role eligible when it has sufficient storage capacity.

Nodes that do not match either rule remain connected and observable, but they are not eligible for
role-dependent placement until later scans show a matching inventory.

`naim-cli node install --role` writes the roles of the node to its configuration, and the node
declares them in its reports. The controller then gives only a declared role, and only to a node
with the hardware for it. For example, a node with a GPU that declares only `storage` is a
`storage` node. The `storage` role of a node with both roles is set at the first report of a new
declaration; an operator can change it later.

## Placement Contracts

### Model Library

Model import and quantization are `naim` workflows, but they are realized on connected
`naim-node` hosts.

Current architectural contract:

- when a model is uploaded or imported, the operator chooses a destination node
- only nodes with enough free capacity for the full resulting artifact are eligible targets
- without quantization, eligible targets may be either `storage` or `compute`
- with quantization, eligible targets must be `compute`
- when quantization is requested, the same `compute` node both stores and quantizes the model
- the node list shown in `naim` must expose role, capacity, telemetry, and current plane
  participation so that placement is explainable

### Plane Placement

Current plane deployment contract:

- each plane chooses an execution node when it is created or edited
- desired-state v2 stores this selection as `placement.execution_node`
- execution-node selection is not exclusive; multiple planes may run on the same connected node
- any connected node that passes role, capacity, and policy checks may accept a plane
- by default all plane containers run on that selected execution node
- `placement.worker_nodes` (optional, one node for each worker) puts workers on other nodes; a
  replica infer runs on the node of its workers. Each named node must be a connected worker.
- the removed fields `topology`, `placement.primary_node`, `<service>.node`, `worker.assignments`
  and `<app>.volumes` are rejected; the controller changes stored records once at start
- `app` containers are the exception and may be deployed to an external host over SSH
- when a plane runs replicated `skills-<plane>` containers, they must live on the same machine as
  the plane's `app` container, or on the selected execution node when there is no external app host
- `skill-runner-<plane>` (with `skills.programs.enabled`) runs on the node of `skills-<plane>`
- plane creation must capture the SSH address plus either a key path or username/password for that
  external app host
- plane creation still captures worker count and soft GPU allocation intent
- workers may share GPUs; the allocation is soft rather than exclusive

The current implementation keeps worker count and infer topology tightly coupled, but the hard
validator guarantee today is narrower: for replica-parallel `llama.cpp`, `runtime.workers`
must be divisible by `infer.replicas`, and the workers of one replica must be on one node.
Documentation should not overstate this as a universal `worker_count == infer_count` invariant.

## Runtime And Data Flow

The main architecture seam is:

`desired state -> node registry + scheduler -> host assignments -> naim-node realization -> telemetry/observations -> controller-derived readiness`

The interaction seam remains controller-owned:

`client request -> naim controller session lookup/restore -> prompt reconstruction -> runtime inference -> controller persistence + response shaping`

Runtime containers are still materialized from controller-rendered artifacts and node-local runtime
configs, but the networked node registry is now a first-class architectural layer between
controller policy and runtime execution.

## Schema Versioning

The SQLite schema is versioned in C++, and the version-gated blocks in
`common/src/state/sqlite_store_schema.cpp` are the source of truth for schema
evolution. There are no SQL migration files (the former
`migrations/0001_initial.sql` was unused and has been removed).

- `schema_migrations(version, applied_at)` is the registry: every database
  records the highest schema version applied to it.
- `kCurrentSchemaVersion` (in `common/include/naim/state/sqlite_store_schema.h`)
  is the highest version this build can apply.
- `InitializeSchema` ensures the registry, reads the version, and returns on a
  single SELECT when the database is already current. Otherwise it applies the
  pending version blocks (version 1 is the historical baseline, applied
  idempotently to pre-versioning databases) and stamps the new version.
  Version 2 creates the network snapshot table and its index. It also
  restores the SSH session key column if a version 1 database lacks it.
  The version 2 changes and version stamp share one transaction.
- Schema changes are added as `if (version < N) { ... }` blocks plus a bump of
  `kCurrentSchemaVersion`; the gate runs under the canonical store lock, so
  concurrent initializations cannot race.

This gate is also what makes the many per-request `ControllerStore::Initialize()`
call sites cheap: after the first initialization of a database path, each call
is a single registry read instead of the full DDL run.

## Supported Topologies

The architecture must support all of these as normal cases:

- remote `naim` with many outbound-connected `naim-node` agents
- mixed clusters where some nodes are `Storage` and others are `Worker`
- a co-located install where `naim` and `naim-node` run on the same machine

In the co-located case, the machine participates in the node registry like any other managed node.
Co-location is a supported deployment shape, not a special debug-only shortcut.
