# Safe Batch Import

`Assimp::SafeBatchImporter` imports untrusted batches without allowing one bad
asset to terminate the whole task. It is intended for user-generated content
pipelines where the model bytes and their external dependencies are not trusted.

## Usage

```cpp
#include <assimp/SafeBatchImport.h>
#include <assimp/postprocess.h>

Assimp::BatchImportPlayer player;
player.id = "player-42";
player.rootPath = "/srv/content/player-42";
player.retainedMemoryBytes = 128u * 1024u * 1024u;

Assimp::BatchImportAsset asset;
asset.playerId = player.id;
asset.path = "models/avatar.obj";
asset.postProcessFlags = aiProcess_Triangulate;

Assimp::BatchImportOptions options;
options.maxImportGrowthBytesPerAsset = 128u * 1024u * 1024u;
options.timeoutMilliseconds = 10000;

Assimp::SafeBatchImporter importer(options);
Assimp::BatchImportReport report = importer.Import({ player }, { asset });

for (Assimp::BatchImportResult &result : report.results) {
    if (result.Succeeded()) {
        consume(result.scene.get());
    } else {
        log_rejection(result.playerId, result.path, result.status, result.error);
    }
}
```

## Isolation Model

- **Per-asset rejection.** Every asset has its own result. A rejected, timed
  out, memory-limited, or crashed asset does not stop later assets.
- **Per-asset process.** On supported POSIX builds each asset is imported in a
  fresh worker process. A native crash in a parser is observed as
  `BatchImportStatus::Crashed`; it cannot take down the caller.
- **Fresh importer state.** Importers are never reused between assets, so
  importer-local caches cannot leak from one asset or player to another.
- **Per-player roots.** The requested asset and every external file opened while
  importing it are canonicalized and checked against the player's root.
  Symlinks, `..`, and dependency references cannot escape that root.
- **Per-player budgets.** Retained scene memory is accounted separately for each
  player and also against a report-wide cap. One player exhausting its budget
  does not consume another player's budget.

## Hard Limits

`BatchImportOptions` exposes independent limits:

- `maxImportGrowthBytesPerAsset` is a hard address-space growth cap enforced by
  `RLIMIT_AS` in the worker.
- `maxInputFileBytes` and `maxTotalInputBytesPerAsset` bound raw input and
  dependency reads.
- `maxSerializedSceneBytes` bounds the worker-to-caller scene handoff.
- `timeoutMilliseconds` terminates hung workers with `SIGKILL`.
- `defaultPlayerRetainedBytes` and `maxRetainedSceneBytesTotal` bound retained
  scene memory in the report.

The caller can release retained scenes between batches by destroying the
`BatchImportReport`, or by processing results incrementally in application code.

## Handoff

A successful worker serializes the imported scene to an in-memory `assbin`
blob. The caller decodes that bounded blob into an `aiScene`. The blob is produced
by Assimp's own exporter after the child scene has been validated. If a worker
crashes or exceeds its limits, no blob is accepted from it.

## In-Process Fallback

On platforms without `fork`, process isolation is unavailable. The default
policy rejects assets with `BatchImportStatus::IsolationUnavailable` rather than
silently importing them unsafely. Applications that cannot use process isolation
may set `allowInProcessFallback = true`; this retains exception, importer-state,
root, and retained-memory isolation, but cannot contain a native parser crash or
enforce the worker address-space growth cap.

Import is synchronous and one asset is processed at a time. Calls on the same
instance are serialized. This keeps the peak memory and process count
deterministic; callers that need throughput can run independent
`SafeBatchImporter` instances for different players on separate threads.
