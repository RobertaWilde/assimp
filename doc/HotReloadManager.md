# Versioned Asset Hot Reload

`HotReloadManager` provides immutable, atomically switchable asset snapshots
for a running application. It is intended for the case where a hot update
replaces materials, textures, animation tracks or buffers while old scenes are
still being rendered.

The component lives in `include/assimp/HotReloadManager.h` (public API) and
`code/Common/HotReloadManager.cpp` (implementation).

## Why snapshots

An imported scene is not just one file. A material points at texture resources,
and an animation can reference external buffers or tracks. If the loader writes
new files over the paths used by a live scene, the next frame can read a mix of
old and new data. That mix is what produces the visible "old texture on a new
material" failure, including the purple/black fallback material.

The manager therefore never mutates the active version:

```
storage/
  staging/<transaction-id>/
  versions/<generation>-<tag>-<unique>/
```

Each committed version directory is a self-contained view. Resources that did
not change are carried forward with a hard link when the filesystem supports
it, otherwise with a copy. A `HotReloadSnapshot` owns its directory and all
path lookups are read-only. Old scenes keep old snapshots, new scenes get the
new snapshot, and both can be alive at the same time.

The baseline directory supplied in `HotReloadOptions::baselineDirectory` is
read-only and is never deleted by the manager.

## Basic usage

```cpp
Assimp::HotReloadOptions options;
options.storageDirectory = "/game/cache/hot-reload";
options.baselineDirectory = "/game/content/base";

Assimp::HotReloadManager manager(options);
std::string error;
if (!manager.Initialize(&error)) {
    // report error
}

// The running frame keeps this scene and its snapshot alive.
std::unique_ptr<Assimp::HotReloadScene> oldScene =
        manager.LoadScene("characters/hero.obj", 0, &error);

// A download thread stages into a private transaction. Other download threads
// may stage into the same transaction concurrently.
std::unique_ptr<Assimp::HotReloadTransaction> update =
        manager.BeginUpdate("build-42", &error);
update->StageFile("textures/hero_diffuse.png", downloadedTexturePath, &error);
update->StageFile("materials/hero.mtl", downloadedMaterialPath, &error);
if (!update->Commit(&error)) {
    // Active snapshot is still the old version; the candidate was removed.
}

// A new scene is pinned to the newly active snapshot.
std::unique_ptr<Assimp::HotReloadScene> newScene =
        manager.LoadScene("characters/hero.obj", 0, &error);

// The old scene still resolves the old texture path. The new scene resolves
// the new one. Neither call consults the manager's current active pointer.
std::string oldTexture = oldScene->ResolveMaterialTexture(
        *oldMaterial, aiTextureType_DIFFUSE, 0);
std::string newTexture = newScene->ResolveMaterialTexture(
        *newMaterial, aiTextureType_DIFFUSE, 0);
```

`HotReloadManager::ApplyUpdateFromDirectory` is a convenience wrapper around
`BeginUpdate`, `StageDirectory` and `Commit`.

## Requirements mapping

### Old and new resources coexist

`HotReloadSnapshot::Resolve` maps a logical path to a precomputed absolute path
inside the snapshot's version directory. `HotReloadScene` permanently owns the
snapshot that produced its `aiScene`. A material reference is therefore stable
even after ten further commits or an explicit rollback.

`HotReloadSnapshot::ValidateSceneReferences` additionally checks non-embedded
material texture paths against the snapshot, animation node channels against
the scene's node tree, and mesh animation channels against the scene's meshes.
It returns exact material/slot and target coordinates in a bounded report.

### Frame time stays within 1.20x of baseline

The frame path is `AcquireSnapshot()` plus `Snapshot::Resolve()`:

- `AcquireSnapshot` takes a shared lock for one shared-pointer copy.
- `Resolve` is one hash lookup plus a string copy; normalized keys and physical
  paths are prepared at commit time, not per frame.
- A commit performs staging, copying/hard-linking, validation and snapshot
  construction outside the active-snapshot lock.
- Only the final pointer swap, plus a small rollback-history update, takes the
  exclusive lock. Superseded version directories are destroyed after the lock
  is released.

The standalone gate `hot_reload_bench` models 64 material/texture/animation
references per frame and performs ten commits spread across the measurement:

```bash
./build/bin/hot_reload_bench 1000000 64
```

It prints the baseline and concurrent P99 and exits non-zero above a 1.20x
ratio. On the reference machine repeated default-build runs measured ratios
between about 0.97 and 1.11.

### Failed updates roll back to the old version

Staging errors and commit errors never touch the active snapshot. Before a
commit is visible, the candidate must:

1. be frozen into its own version directory;
2. carry forward all unchanged resources;
3. pass the optional `HotReloadOptions::validator` callback;
4. stay inside the resource, byte and path limits.

If any step fails, the candidate directory is removed, the active generation
and version tag stay unchanged, and `HotReloadStatus::failedUpdates` is
incremented. A validator exception is contained and treated as rejection.

In addition, the most recent previous snapshot is retained for explicit
`Rollback()`. `rollbackDepth` is bounded by the hard ceiling of 16 and defaults
to 1. `Rollback()` swaps back to the retained snapshot immediately; scenes
already pinned to the rolled-back version remain valid until their handles are
released.

### Concurrent download and loading do not conflict

- Every transaction owns an independent staging directory and can be written by
  multiple download threads. Duplicate logical paths are rejected.
- Multiple transactions may stage concurrently.
- Commits and rollbacks are serialized with each other, but readers only share
  the active-pointer lock.
- Snapshots and their resource maps are immutable. Concurrent `Resolve`,
  `Read`, `ValidateSceneReferences` and `LoadScene` calls do not mutate shared
  state.
- The importer bridge is a read-only `IOSystem`; it refuses write/create/delete
  operations.

### Ten updates leave no old resources behind

Version retention is bounded, not historical growth. With the default
`rollbackDepth = 1`, after each commit there is at most the active version plus
one previous version. Older directories are deleted as soon as the last
snapshot referencing them is released.

When ten sequential updates are complete:

```cpp
Assimp::HotReloadStatus status = manager.GetStatus();
// status.versionDirectories is at most 2 while rollback is enabled.

manager.DropRollbackHistory();
status = manager.GetStatus();
// status.versionDirectories is now exactly 1: the active version.
```

`GetStatus().versionDirectories` counts directories under `versions/`.
`DropRollbackHistory()` does not delete directories still pinned by application
snapshots; those are removed when the last `HotReloadSnapshotPtr` /
`HotReloadScene` using them is destroyed.

## Safety and resource bounds

- Logical paths must be relative. Absolute paths, drive-qualified paths,
  embedded NUL bytes and `..` components are rejected.
- Only regular files are staged; symlinks and special files are skipped.
- `maxResources`, `maxStagedBytes`, `maxPathBytes` and `rollbackDepth` are
  clamped to hard ceilings.
- `Snapshot::Read` refuses files larger than the configured byte budget.
- `ValidateSceneReferences` walks node trees iteratively and caps its issue and
  name indexes by the configured resource budget.
- The baseline and all committed version directories are treated as read-only.
- Use one manager per storage directory. `Initialize` removes orphaned
  staging/version directories by default because no state survives a process
  restart.

## Verification

```bash
cmake -G Ninja -DASSIMP_BUILD_TESTS=ON -DASSIMP_WARNINGS_AS_ERRORS=ON -S . -B build
cmake --build build --target unit hot_reload_bench
./build/bin/unit --gtest_filter="utHotReloadManager.*"
./build/bin/hot_reload_bench 1000000 64
```

`utHotReloadManager` covers old/new scene coexistence, pinned scenes after
rollback, validator rejection and exception containment, path traversal,
duplicate staging, staging budgets, concurrent readers during ten commits,
concurrent staging threads, ten-update directory cleanup, and material/animation
reference validation.
