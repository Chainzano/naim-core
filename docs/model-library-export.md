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

Use `naim::client::AcquireCachedModel` in `naim/client/model_cache.h`.
Pass the authenticated client, library ID, pinned SHA-256, size in bytes,
an owner-only cache directory and a byte quota. Hold the returned lease
while the consumer uses the file. The result also reports whether it
downloaded the file and how many entries it removed. Allow for Base64 and
JSON overhead in the client response limit.

One advisory lock serializes changes within each cache. On a miss, the
client evicts the least recently used files in the cache until the new
file fits. It skips files with an active lease and any additional digests
that the caller marks as in use. The CLI uses this callback to protect
models mounted in NAIM containers after the CLI process exits. If the
cache cannot reclaim enough space, the request fails before eviction.
Only files named as a lowercase SHA-256 followed by `.gguf` count against
the cache quota. Keep unrelated files elsewhere.

The client checks every response and verifies the total size and SHA-256
before it publishes the staging file. For HTTP 500, 502, 503 or 504, it
retries the same offset up to three times within the deadline. After a
failed transfer, the next request starts from byte zero. Final files are
read-only for container mounts.

Pass a null client for cache-only use. A missing or corrupt file returns
an empty lease without a download or eviction. A verified hit updates the
last-use time and holds a lease. `HasCachedModel` checks for the cache file
by type, owner and size. Verify its SHA-256 through `AcquireCachedModel`
before use.
