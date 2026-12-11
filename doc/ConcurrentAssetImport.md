# Concurrent Asset Import

`Assimp::ConcurrentAssetImporter` imports many assets with bounded memory,
verified material/texture bindings, resumable progress and content-addressed
texture extraction.

## The failure this addresses

`IOSystem` used to store one current-directory stack for the whole handler.
Batch importers and concurrent importers can share a filesystem backend while
each keeps its own handler. In that setup one import could pop a directory
pushed by another import. A material library was then opened relative to the
wrong asset and the asset acquired another asset's texture reference.

The fix has two parts:

- `IOSystem` keeps a directory stack per thread. Push, pop and current-directory
  queries from different threads no longer see each other's state.
- `BaseImporter::ReadFile` restores the thread's directory depth after every
  import, including imports that throw. A failed parser cannot leave a stale
  directory that affects the next asset on the same worker.
- `EmbedTexturesProcess` resolves relative texture references against the
  owning asset directory before falling back to the process working directory.
  A same-named decoy file in the working directory can no longer win over the
  asset's own texture.

## Usage

```cpp
#include <assimp/ConcurrentAssetImport.h>
#include <assimp/DefaultIOSystem.h>

Assimp::ConcurrentAssetOptions options;
options.workerThreads = 8;
options.maxAssetBytes = 64u * 1024u * 1024u;
options.maxInFlightBytes = 512u * 1024u * 1024u;
options.maxRetainedBytes = 512u * 1024u * 1024u;
options.sharedIOSystem = std::make_shared<Assimp::DefaultIOSystem>();
options.checkpointDirectory = "/srv/import-checkpoints";
options.extractTextures = true;
options.textureOutputDirectory = "/srv/import-textures";

Assimp::ConcurrentAssetImporter importer(options);

Assimp::ConcurrentAssetRequest request;
request.assetId = "player-42/avatar";
request.path = "/srv/content/player-42/avatar/model.obj";
request.postProcessFlags = aiProcess_Triangulate;

Assimp::ConcurrentAssetReport report = importer.Run({ request });
for (Assimp::ConcurrentAssetResult &result : report.results) {
    if (!result.Succeeded()) {
        log_rejection(result.assetId, result.status, result.error);
    }
}
```

## Texture correctness

Each asset gets a fresh `Importer`, so importer-local buffers and material state
never cross asset or thread boundaries. With `embedTextures` enabled,
`aiProcess_EmbedTextures` copies every external texture into the owning scene.
The result records one `AssetTextureBinding` per material texture slot,
including the resolved path or embedded index, byte count and content digest.
`ComputeTextureDigest` produces a stable digest over the material identity,
slot, reference and content hash.

An asset is rejected if a referenced texture cannot be resolved or read. It is
never reported as successful with a partial or guessed mapping. A request can
also carry `expectedTextureDigest`; a mismatch is rejected and counted in
`report.textureMismatches`.

When `extractTextures` is enabled, every texture is written below
`textureOutputDirectory/<assetId>/<contentDigest>.<ext>`. The file name comes
from the content hash and writes use a temporary file followed by an atomic
rename. Two different textures cannot overwrite each other, even when assets use
the same source file name.

## Memory bound

A worker reserves `request.estimatedBytes` or `maxAssetBytes` before importing.
The sum of reservations never exceeds `maxInFlightBytes`, except that a single
asset larger than the configured in-flight budget is still allowed to make
progress. A scene larger than `maxAssetBytes` is released and reported as
`MemoryLimited`.

Retained scenes are charged against `maxRetainedBytes`. Once that budget is
full, later successful assets keep their texture bindings and digest but their
`scene` pointer is released and `sceneRetained` is false.

A report owns its retained scenes. Destroy the previous report before starting
another run on the same importer if the new run should have the full retained
budget available; otherwise the still-live scenes continue to count against the
budget.

The peak upper bound for a run is:

```text
maxInFlightBytes + maxRetainedBytes
```

`ConcurrentAssetReport` exposes `peakInFlightBytes`, `peakRetainedBytes` and
`peakResidentBytes` so callers can verify the configured bound.

## Resume

`checkpointDirectory` enables an append-only journal. A request is written as
`Running` before import and as `Succeeded` or `Failed` afterwards. A later run
with `resume` enabled skips assets whose request key and texture digest still
match. Request keys include the path, post-process flags, embedding and
verification mode, extraction settings and the per-asset byte cap, so changing
the policy forces a fresh import.

`Running` records left by an interrupted process are counted in
`report.recovered` and imported again. Canceled or interrupted runs leave
unfinished assets pending; they do not produce false success records.

## Throughput

Concurrent import uses the same import work as a sequential run, distributed
over a bounded worker pool. The repository benchmark imports 64 textured meshes
(120 x 120 grid each) once with one worker and once with eight workers. On the
development machine the measured rates were approximately 298 assets/s
sequential and 837 assets/s concurrent, about 2.8 times the baseline. The test
asserts that concurrent throughput is at least 90% of the sequential baseline.

Very small files are dominated by thread scheduling and filesystem overhead; the
90% gate is meaningful for assets with enough parsing work to amortize those
costs, which is also the production shape of this workload.

## Scale

The `tenThousandAssetsHaveNoMismatchedTextures` test imports 10,000 independent
textured OBJ assets concurrently and checks every material binding against the
expected texture content. It also verifies that no asset is rejected and that
the mismatch counter stays at zero.

## Running the tests

```bash
cmake -G Ninja -DASSIMP_BUILD_TESTS=ON -S . -B build
cmake --build build --target unit
./build/bin/unit --gtest_filter="IOSystemTest.*:ConcurrentAssetImportTest.*"
```
