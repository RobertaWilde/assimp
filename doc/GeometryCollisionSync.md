# Geometry and Collision Sync

`GeometryCollisionSync` is a pipeline component for assets that look correct in
an editor but drift after export or runtime import. It builds a deterministic
canonical representation of world-space geometry and collision proxies,
compares editor and runtime snapshots with tolerance, and provides a resumable,
thread-isolated batch importer for large asset jobs.

The public API is declared in `include/assimp/GeometryCollisionSync.h`. The
implementation is in `code/Common/GeometryCollisionSync.cpp`.

## Consistency model

`GeometryCollisionSync::BuildSnapshot` walks `aiScene::mRootNode`, accumulates
each node's world transform, and creates one canonical record for every
node-to-mesh reference. A record contains:

- Stable node path, source mesh index and mesh name.
- World-transformed vertices.
- Fan-triangulated canonical triangles.
- Bounds, indexed geometry hash, topology hash and an order-independent
  triangle-soup shape hash.

Collision proxies are selected from mesh/node names using tokens such as
`collision`, `collider`, `_col`, `col_`, `phys`, `physics`, `UCX_`, `UBX_`,
`UCP_` and `USP_`. If no explicit proxy is present and
`useRenderMeshesAsCollision` is enabled, the canonical render triangles are
also used as the conservative collision representation.

`GeometryCollisionSync::Compare` first matches records by stable node identity.
Records whose hierarchy or mesh naming differs after an export round trip are
then matched by role and lower-case mesh name. Triangle sets are compared as a
multiset in world space with absolute and relative tolerance. This tolerates
index duplication caused by some importers while still detecting scale,
transform, bounds and collision-proxy differences.

`CompareFiles` imports two paths with fresh `Assimp::Importer` instances.
`VerifyExportRoundTrip` exports an editor `aiScene` through Assimp's exporter,
re-imports the exported file with the runtime flags and compares the two
canonical scenes.

## Resumable batch import

`ResumableAssetImportCoordinator` runs a bounded worker pool. Every asset uses a
fresh `Assimp::Importer`; scenes, importer state and canonical snapshots are
not shared between tasks. Results are returned in request order.

The checkpoint directory contains `import-checkpoint.journal`, an append-only
record with state transitions:

1. `Running` is appended before import.
2. `Succeeded` or `Failed` is appended after the task.
3. On the next run, stale `Running` records are recovered to `Pending`.
4. Prior `Succeeded` records are skipped when `resumeSucceeded` is true.

Each journal append is flushed and protected by a mutex. The journal is a local
filesystem checkpoint; concurrent threads in one coordinator are isolated by
per-asset importers and per-index result slots. Multiple processes should use
separate checkpoint directories or coordinate ownership of one journal.

## Tests and benchmark

Build the unit target and the standalone gate:

```bash
cmake -G Ninja -DASSIMP_BUILD_TESTS=ON -DASSIMP_WARNINGS_AS_ERRORS=ON -S . -B build
cmake --build build --target unit geometry_collision_sync_bench --parallel 16

./build/bin/unit --gtest_filter='utGeometryCollisionSync.*'
./build/bin/geometry_collision_sync_bench 10000 16 3 500
```

The GoogleTest suite covers identical fingerprints, collision scale drift,
render/collision channel separation, tolerance, invalid indices and non-finite
coordinates, OBJ export round trip, journal recovery, coordinator resume,
concurrent hash isolation, cancel-and-resume and a real 10,000-asset batch.

The benchmark measures direct `Importer::ReadFile` against import plus canonical
snapshot construction on the same generated OBJ workload, reports the median
ratio and fails when the ratio exceeds `1.20`. It also runs the full 10,000
asset checkpointed batch and a second resume pass.

A representative Linux/x86-64 run on a 16-core machine with release builds
reported:

```text
baseline_median_ms=84.1443
enriched_median_ms=83.8436
ratio=0.996427 threshold=1.20
batch_status=0 succeeded=10000 failed=0 elapsed_ms=7328.28
resume_skipped=10000 resume_failed=0 resume_elapsed_ms=19.1124
BENCH_PASS
```

Timing numbers are host- and load-dependent; the executable enforces the gate
instead of relying on the recorded sample.

## Minimal usage

```cpp
#include <assimp/GeometryCollisionSync.h>

using namespace Assimp;

GeometryCollisionOptions options;
GeometryCollisionReport report = GeometryCollisionSync::CompareFiles(
        "editor_export/model.obj", "runtime/model.obj",
        aiProcess_Triangulate, options);

if (!report.consistent) {
    for (const GeometryCollisionDifference& difference : report.differences) {
        // difference.kind, stableId, message and measured tolerances.
    }
}

AssetBatchOptions batchOptions;
batchOptions.checkpointDirectory = "/var/cache/asset-import/checkpoint";
batchOptions.workerThreads = 8;

ResumableAssetImportCoordinator coordinator(batchOptions);
AssetBatchReport batch = coordinator.Run(requests);
```

For an interrupted process, construct a new coordinator with the same
checkpoint directory and call `Run` again. Stale `Running` tasks are recovered
and completed `Succeeded` assets are skipped unless resume is disabled.
