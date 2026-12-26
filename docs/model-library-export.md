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

## Export a vLLM model directory

Use an owner-controlled local directory for approved bundles. Set
`NAIM_MODEL_BUNDLE_EXPORT_ROOT` to the canonical path of that directory.
Register the same path in `NAIM_NODE_MODEL_LIBRARY_ROOTS`. This option is
separate from `NAIM_MODEL_EXPORT_ROOT` for GGUF.

1. For each model, put its files in one direct child directory of the bundle
   export root. Keep the files immutable during service. A bundle has a
   `config.json`, safetensors weights and the tokenizer files for this model.
   The export refuses symbolic links and paths inside a child directory.
2. Run `python3 scripts/prepare-model-bundle.py /absolute/path/to/model`.
   Use `--file NAME` for each selected file when the source has extra assets.
   The script writes `.naim-bundle.json` and prints its SHA-256. Pin that digest
   in the miner configuration. Verify the source model before preparing it.
3. For sharded weights, include `model.safetensors.index.json`. Its
   `weight_map` must reference exactly the selected safetensors weights.
   Every reference uses a file name. The bundle format covers data files
   and excludes Python code, pickle weights and nested paths.
4. Call `models.list`. Select the `model-directory` row with
   `compute_export=true`. Copy its library ID, confirm `bundle_sha256` and
   record the sum `size_bytes`. The library ID describes the catalog entry.
   The bundle digest pins the manifest and every file digest.

Every caller with `controller:read` can read all prepared bundles in this
root. Set the option only on an instance that can expose these files to
its readers. Revoke a bundle by removing its manifest. This stops further
export. It cannot revoke a file already downloaded to an offline miner.
Use a dedicated controller on the storage host for an isolated test.

### Read a bundle

`models.bundle_manifest` uses `GET /api/v1/model-library/bundle-manifest`
with `model_id`. It returns the exact canonical manifest bytes.

`models.bundle_chunk` uses `GET /api/v1/model-library/bundle-chunk` with
`sha256`, `file` and `offset`. The digest identifies the prepared manifest.
The file index starts at zero. The offset is a decimal byte count. The
response contains up to 8 MiB of raw file bytes. The controller does not
accept a file path from the caller. Chunk requests read only the dedicated
export root. They avoid a broader catalog scan or a database write.

`AcquireCachedModelBundle` verifies the manifest, each file and the shard
index. It publishes the flat directory at `bundle-<manifest SHA-256>` only
after verification. Mount this directory read-only in the inference
container. A shared lease protects it until execution completes.
`HasCachedModelBundle` checks the manifest, file types and sizes.
An offline acquisition still checks every file digest.

Bundles and GGUF share one quota and cleanup policy. Use the same quota
and directory for all devices on a miner. Report digests of resident bind
mounts through the protection callback. A cache miss holds the quota lock
until the download ends or times out. Prefetch large models before admitting
timed jobs. After an interrupted transfer the next admission discards the
staging directory and begins the download again.
