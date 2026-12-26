# Model library export

Use this Linux controller option to supply local inference hosts with
single-file GGUF models. Export is disabled by default.

1. Create a dedicated directory for files that may be distributed to
   **all callers with controller:read**. Keep it under operator control.
   Keep the source files immutable during transfer.
2. Register this directory as a local library root. For a test controller,
   set `NAIM_NODE_MODEL_LIBRARY_ROOTS` to its absolute path.
3. Set `NAIM_MODEL_EXPORT_ROOT` to the canonical path of that same directory.
   Restart the controller with the new environment. Use HTTPS or an isolated
   loopback connection.
4. Call `models.list`. Select a row with `compute_export=true`. Copy its
   `id` and use an independently verified file SHA-256. A library ID may
   encode a location. It is not a content digest.

The export root cannot be the filesystem root. The controller checks a
unique library ID, a direct child path, a regular file, GGUF magic, a single
part and the reported size. It refuses final symbolic links. Keep other
model stores outside the export root.

## Read a chunk

Call `models.export` with `model_id` and a decimal byte `offset`.
The route is `GET /api/v1/model-library/export`. The client cannot specify
a filesystem path. The operation has no MCP tool.

The JSON response contains `model_id`, `offset`, `size_bytes` and
`data_base64`. Decode the block and advance the offset by the byte count.
A block contains at most 1 MiB before encoding. The final offset returns
an empty block. An offset past the end returns 416.

## Client cache

Use `naim::client::EnsureModelCached` in `naim/client/model_cache.h`.
Pass an authenticated client, the library ID, pinned SHA-256, size in bytes,
an owner-only cache directory and a byte quota. The function returns true
for a download and false for a verified hit. Allow for Base64 and JSON
overhead when setting the client response limit.

One advisory lock serializes changes within each cache. On a miss, the
client checks the quota and writes a private staging file. It checks every
response, the total size and SHA-256 before atomic publication. For HTTP 500, 502, 503 or 504,
the client retries the same offset up to three times within the deadline.
After a failed transfer, the next request starts from byte zero. A later call removes interrupted staging
data. Final files are read-only to support read-only container mounts.
Keep the directory private. The quota counts GGUF files. The cache does
not remove valid entries to free space. Retire unused files only after
the associated workloads stop.
