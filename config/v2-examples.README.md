# Desired State v2 Examples

These compact `desired-state.v2.json` examples exercise the current renderer breadth.
The shipped LLM examples use `llama.cpp` replicas. Each replica runs `llama-server` on the GPUs
of its workers, and all workers of one replica are on one node:

- `v2-llm-backend-only`:
  pure LLM backend with no application container, suitable for external clients such as Maglev
- `v2-gpu-worker`:
  compute plane with custom GPU workers and no model or infer service
- `v2-llm-with-app`:
  conventional LLM plane with an attached application container
- `v2-llama-backend`:
  two `llama.cpp` replicas, one on a local node and one on a remote node
- `v2-llama-replicas`:
  three `llama.cpp` replicas on one node, with a gateway infer in front of them

The renderer expands these compact specs into the current internal `DesiredState` shape in
`common/src/state/state_json.cpp`.
